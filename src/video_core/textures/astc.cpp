// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 The University of North Carolina at Chapel Hill
// SPDX-License-Identifier: Apache-2.0

// Please send all BUG REPORTS to <pavel@cs.unc.edu>.
// <http://gamma.cs.unc.edu/FasTC/>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstring>
#include <latch>
#include <span>
#include <vector>

// MSVC has no __SSE4_1__, so the CPU is also checked before the code is used.
#if defined(ARCHITECTURE_x86_64) &&                                                                \
    (defined(__SSE4_1__) || (defined(_MSC_VER) && !defined(__clang__)))
#define ASTC_SSE41 1
#include <smmintrin.h>
#endif

#include <boost/container/static_vector.hpp>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/cpu_features.h"
#include "common/scope_exit.h"
#include <ranges>
#include "video_core/textures/astc.h"
#include "video_core/textures/workers.h"

class InputBitStream {
public:
    constexpr explicit InputBitStream(std::span<const u8> data, size_t start_offset = 0)
        : cur_byte{data.data()}, total_bits{data.size()}, next_bit{start_offset % 8} {}

    constexpr size_t GetBitsRead() const {
        return bits_read;
    }

    constexpr bool ReadBit() {
        if (bits_read >= total_bits * 8) {
            return 0;
        }
        const bool bit = ((*cur_byte >> next_bit) & 1) != 0;
        ++next_bit;
        while (next_bit >= 8) {
            next_bit -= 8;
            ++cur_byte;
        }
        ++bits_read;
        return bit;
    }

    constexpr u32 ReadBits(std::size_t nBits) {
        u32 ret = 0;
        for (std::size_t i = 0; i < nBits; ++i) {
            ret |= (ReadBit() & 1) << i;
        }
        return ret;
    }

    template <std::size_t nBits>
    constexpr u32 ReadBits() {
        u32 ret = 0;
        for (std::size_t i = 0; i < nBits; ++i) {
            ret |= (ReadBit() & 1) << i;
        }
        return ret;
    }

private:
    const u8* cur_byte;
    size_t total_bits = 0;
    size_t next_bit = 0;
    size_t bits_read = 0;
};

class OutputBitStream {
public:
    constexpr explicit OutputBitStream(u8* ptr, std::size_t bits = 0, std::size_t start_offset = 0)
        : cur_byte{ptr}, num_bits{bits}, next_bit{start_offset % 8} {}

    constexpr std::size_t GetBitsWritten() const {
        return bits_written;
    }

    constexpr void WriteBitsR(u32 val, u32 nBits) {
        for (u32 i = 0; i < nBits; i++) {
            WriteBit((val >> (nBits - i - 1)) & 1);
        }
    }

    constexpr void WriteBits(u32 val, u32 nBits) {
        for (u32 i = 0; i < nBits; i++) {
            WriteBit((val >> i) & 1);
        }
    }

private:
    constexpr void WriteBit(bool b) {
        if (bits_written >= num_bits) {
            return;
        }

        const u32 mask = 1 << next_bit++;

        // clear the bit
        *cur_byte &= static_cast<u8>(~mask);

        // Write the bit, if necessary
        if (b)
            *cur_byte |= static_cast<u8>(mask);

        // Next byte?
        if (next_bit >= 8) {
            cur_byte += 1;
            next_bit = 0;
        }
    }

    u8* cur_byte;
    std::size_t num_bits;
    std::size_t bits_written = 0;
    std::size_t next_bit = 0;
};

template <typename IntType>
class Bits {
public:
    explicit Bits(const IntType& v) : m_Bits(v) {}

    Bits(const Bits&) = delete;
    Bits& operator=(const Bits&) = delete;

    u8 operator[](u32 bitPos) const {
        return static_cast<u8>((m_Bits >> bitPos) & 1);
    }

    IntType operator()(u32 start, u32 end) const {
        if (start == end) {
            return (*this)[start];
        } else if (start > end) {
            u32 t = start;
            start = end;
            end = t;
        }

        u64 mask = (1 << (end - start + 1)) - 1;
        return (m_Bits >> start) & static_cast<IntType>(mask);
    }

private:
    const IntType& m_Bits;
};

enum class IntegerEncoding { JustBits, Quint, Trit };

struct IntegerEncodedValue {
    constexpr IntegerEncodedValue() = default;

    constexpr IntegerEncodedValue(IntegerEncoding encoding_, u32 num_bits_)
        : encoding{encoding_}, num_bits{num_bits_} {}

    constexpr bool MatchesEncoding(const IntegerEncodedValue& other) const {
        return encoding == other.encoding && num_bits == other.num_bits;
    }

    // Returns the number of bits required to encode num_vals values.
    constexpr u32 GetBitLength(u32 num_vals) const {
        u32 total_bits = num_bits * num_vals;
        if (encoding == IntegerEncoding::Trit) {
            total_bits += (num_vals * 8 + 4) / 5;
        } else if (encoding == IntegerEncoding::Quint) {
            total_bits += (num_vals * 7 + 2) / 3;
        }
        return total_bits;
    }

    IntegerEncoding encoding{};
    u32 num_bits = 0;
    u32 bit_value = 0;
    union {
        u32 quint_value = 0;
        u32 trit_value;
    };
};

// Returns a new instance of this struct that corresponds to the
// can take no more than mav_value values
static constexpr IntegerEncodedValue CreateEncoding(u32 mav_value) {
    while (mav_value > 0) {
        u32 check = mav_value + 1;

        // Is mav_value a power of two?
        if (!(check & (check - 1))) {
            return IntegerEncodedValue(IntegerEncoding::JustBits, std::popcount(mav_value));
        }

        // Is mav_value of the type 3*2^n - 1?
        if ((check % 3 == 0) && !((check / 3) & ((check / 3) - 1))) {
            return IntegerEncodedValue(IntegerEncoding::Trit, std::popcount(check / 3 - 1));
        }

        // Is mav_value of the type 5*2^n - 1?
        if ((check % 5 == 0) && !((check / 5) & ((check / 5) - 1))) {
            return IntegerEncodedValue(IntegerEncoding::Quint, std::popcount(check / 5 - 1));
        }

        // Apparently it can't be represented with a bounded integer sequence...
        // just iterate.
        mav_value--;
    }
    return IntegerEncodedValue(IntegerEncoding::JustBits, 0);
}

static constexpr std::array<IntegerEncodedValue, 256> MakeEncodedValues() {
    std::array<IntegerEncodedValue, 256> encodings{};
    for (std::size_t i = 0; i < encodings.size(); ++i) {
        encodings[i] = CreateEncoding(static_cast<u32>(i));
    }
    return encodings;
}

static constexpr std::array<IntegerEncodedValue, 256> ASTC_ENCODINGS_VALUES = MakeEncodedValues();

namespace Tegra::Texture::ASTC {
using IntegerEncodedVector = boost::container::static_vector<
    IntegerEncodedValue, 256,
    boost::container::static_vector_options<
        boost::container::inplace_alignment<alignof(IntegerEncodedValue)>,
        boost::container::throw_on_overflow<false>>::type>;

static void DecodeTritBlock(InputBitStream& bits, IntegerEncodedVector& result, u32 nBitsPerValue) {
    // Implement the algorithm in section C.2.12
    std::array<u32, 5> m;
    std::array<u32, 5> t;
    u32 T;

    // Read the trit encoded block according to
    // table C.2.14
    m[0] = bits.ReadBits(nBitsPerValue);
    T = bits.ReadBits<2>();
    m[1] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBits<2>() << 2;
    m[2] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBit() << 4;
    m[3] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBits<2>() << 5;
    m[4] = bits.ReadBits(nBitsPerValue);
    T |= bits.ReadBit() << 7;

    u32 C = 0;

    Bits<u32> Tb(T);
    if (Tb(2, 4) == 7) {
        C = (Tb(5, 7) << 2) | Tb(0, 1);
        t[4] = t[3] = 2;
    } else {
        C = Tb(0, 4);
        if (Tb(5, 6) == 3) {
            t[4] = 2;
            t[3] = Tb[7];
        } else {
            t[4] = Tb[7];
            t[3] = Tb(5, 6);
        }
    }

    Bits<u32> Cb(C);
    if (Cb(0, 1) == 3) {
        t[2] = 2;
        t[1] = Cb[4];
        t[0] = (Cb[3] << 1) | (Cb[2] & ~Cb[3]);
    } else if (Cb(2, 3) == 3) {
        t[2] = 2;
        t[1] = 2;
        t[0] = Cb(0, 1);
    } else {
        t[2] = Cb[4];
        t[1] = Cb(2, 3);
        t[0] = (Cb[1] << 1) | (Cb[0] & ~Cb[1]);
    }

    for (std::size_t i = 0; i < 5; ++i) {
        IntegerEncodedValue& val = result.emplace_back(IntegerEncoding::Trit, nBitsPerValue);
        val.bit_value = m[i];
        val.trit_value = t[i];
    }
}

static void DecodeQuintBlock(InputBitStream& bits, IntegerEncodedVector& result,
                             u32 nBitsPerValue) {
    // Implement the algorithm in section C.2.12
    u32 m[3];
    u32 q[3];
    u32 Q;

    // Read the trit encoded block according to
    // table C.2.15
    m[0] = bits.ReadBits(nBitsPerValue);
    Q = bits.ReadBits<3>();
    m[1] = bits.ReadBits(nBitsPerValue);
    Q |= bits.ReadBits<2>() << 3;
    m[2] = bits.ReadBits(nBitsPerValue);
    Q |= bits.ReadBits<2>() << 5;

    Bits<u32> Qb(Q);
    if (Qb(1, 2) == 3 && Qb(5, 6) == 0) {
        q[0] = q[1] = 4;
        q[2] = (Qb[0] << 2) | ((Qb[4] & ~Qb[0]) << 1) | (Qb[3] & ~Qb[0]);
    } else {
        u32 C = 0;
        if (Qb(1, 2) == 3) {
            q[2] = 4;
            C = (Qb(3, 4) << 3) | ((~Qb(5, 6) & 3) << 1) | Qb[0];
        } else {
            q[2] = Qb(5, 6);
            C = Qb(0, 4);
        }

        Bits<u32> Cb(C);
        if (Cb(0, 2) == 5) {
            q[1] = 4;
            q[0] = Cb(3, 4);
        } else {
            q[1] = Cb(3, 4);
            q[0] = Cb(0, 2);
        }
    }

    for (std::size_t i = 0; i < 3; ++i) {
        IntegerEncodedValue& val = result.emplace_back(IntegerEncoding::Quint, nBitsPerValue);
        val.bit_value = m[i];
        val.quint_value = q[i];
    }
}

// Fills result with the values that are encoded in the given
// bitstream. We must know beforehand what the maximum possible
// value is, and how many values we're decoding.
static void DecodeIntegerSequence(IntegerEncodedVector& result, InputBitStream& bits, u32 maxRange,
                                  u32 nValues) {
    // Determine encoding parameters
    IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[maxRange];

    // Start decoding
    u32 nValsDecoded = 0;
    while (nValsDecoded < nValues) {
        switch (val.encoding) {
        case IntegerEncoding::Quint:
            DecodeQuintBlock(bits, result, val.num_bits);
            nValsDecoded += 3;
            break;

        case IntegerEncoding::Trit:
            DecodeTritBlock(bits, result, val.num_bits);
            nValsDecoded += 5;
            break;

        case IntegerEncoding::JustBits:
            val.bit_value = bits.ReadBits(val.num_bits);
            result.push_back(val);
            nValsDecoded++;
            break;
        }
    }
}

struct TexelWeightParams {
    u32 m_Width = 0;
    u32 m_Height = 0;
    bool m_bDualPlane = false;
    u32 m_MaxWeight = 0;
    bool m_bError = false;
    bool m_bVoidExtentLDR = false;
    bool m_bVoidExtentHDR = false;

    u32 GetPackedBitSize() const {
        // How many indices do we have?
        u32 nIdxs = m_Height * m_Width;
        if (m_bDualPlane) {
            nIdxs *= 2;
        }

        return ASTC_ENCODINGS_VALUES[m_MaxWeight].GetBitLength(nIdxs);
    }

    u32 GetNumWeightValues() const {
        u32 ret = m_Width * m_Height;
        if (m_bDualPlane) {
            ret *= 2;
        }
        return ret;
    }
};

static TexelWeightParams DecodeBlockInfo(InputBitStream& strm) {
    TexelWeightParams params;

    // Read the entire block mode all at once
    u16 modeBits = static_cast<u16>(strm.ReadBits<11>());

    // Does this match the void extent block mode?
    if ((modeBits & 0x01FF) == 0x1FC) {
        if (modeBits & 0x200) {
            params.m_bVoidExtentHDR = true;
        } else {
            params.m_bVoidExtentLDR = true;
        }

        // Next two bits must be one.
        if (!(modeBits & 0x400) || !strm.ReadBit()) {
            params.m_bError = true;
        }

        return params;
    }

    // First check if the last four bits are zero
    if ((modeBits & 0xF) == 0) {
        params.m_bError = true;
        return params;
    }

    // If the last two bits are zero, then if bits
    // [6-8] are all ones, this is also reserved.
    if ((modeBits & 0x3) == 0 && (modeBits & 0x1C0) == 0x1C0) {
        params.m_bError = true;
        return params;
    }

    // Otherwise, there is no error... Figure out the layout
    // of the block mode. Layout is determined by a number
    // between 0 and 9 corresponding to table C.2.8 of the
    // ASTC spec.
    u32 layout = 0;

    if ((modeBits & 0x1) || (modeBits & 0x2)) {
        // layout is in [0-4]
        if (modeBits & 0x8) {
            // layout is in [2-4]
            if (modeBits & 0x4) {
                // layout is in [3-4]
                if (modeBits & 0x100) {
                    layout = 4;
                } else {
                    layout = 3;
                }
            } else {
                layout = 2;
            }
        } else {
            // layout is in [0-1]
            if (modeBits & 0x4) {
                layout = 1;
            } else {
                layout = 0;
            }
        }
    } else {
        // layout is in [5-9]
        if (modeBits & 0x100) {
            // layout is in [7-9]
            if (modeBits & 0x80) {
                // layout is in [7-8]
                assert((modeBits & 0x40) == 0U);
                if (modeBits & 0x20) {
                    layout = 8;
                } else {
                    layout = 7;
                }
            } else {
                layout = 9;
            }
        } else {
            // layout is in [5-6]
            if (modeBits & 0x80) {
                layout = 6;
            } else {
                layout = 5;
            }
        }
    }

    assert(layout < 10);

    // Determine R
    u32 R = !!(modeBits & 0x10);
    if (layout < 5) {
        R |= (modeBits & 0x3) << 1;
    } else {
        R |= (modeBits & 0xC) >> 1;
    }
    assert(2 <= R && R <= 7);

    // Determine width & height
    switch (layout) {
    case 0: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x3;
        params.m_Width = B + 4;
        params.m_Height = A + 2;
        break;
    }

    case 1: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x3;
        params.m_Width = B + 8;
        params.m_Height = A + 2;
        break;
    }

    case 2: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x3;
        params.m_Width = A + 2;
        params.m_Height = B + 8;
        break;
    }

    case 3: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x1;
        params.m_Width = A + 2;
        params.m_Height = B + 6;
        break;
    }

    case 4: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 7) & 0x1;
        params.m_Width = B + 2;
        params.m_Height = A + 2;
        break;
    }

    case 5: {
        u32 A = (modeBits >> 5) & 0x3;
        params.m_Width = 12;
        params.m_Height = A + 2;
        break;
    }

    case 6: {
        u32 A = (modeBits >> 5) & 0x3;
        params.m_Width = A + 2;
        params.m_Height = 12;
        break;
    }

    case 7: {
        params.m_Width = 6;
        params.m_Height = 10;
        break;
    }

    case 8: {
        params.m_Width = 10;
        params.m_Height = 6;
        break;
    }

    case 9: {
        u32 A = (modeBits >> 5) & 0x3;
        u32 B = (modeBits >> 9) & 0x3;
        params.m_Width = A + 6;
        params.m_Height = B + 6;
        break;
    }

    default:
        assert(false && "Don't know this layout...");
        params.m_bError = true;
        break;
    }

    // Determine whether or not we're using dual planes
    // and/or high precision layouts.
    bool D = (layout != 9) && (modeBits & 0x400);
    bool H = (layout != 9) && (modeBits & 0x200);

    if (H) {
        const u32 maxWeights[6] = {9, 11, 15, 19, 23, 31};
        params.m_MaxWeight = maxWeights[R - 2];
    } else {
        const u32 maxWeights[6] = {1, 2, 3, 4, 5, 7};
        params.m_MaxWeight = maxWeights[R - 2];
    }

    params.m_bDualPlane = D;

    return params;
}

// Replicates low num_bits such that [(to_bit - 1):(to_bit - 1 - from_bit)]
// is the same as [(num_bits - 1):0] and repeats all the way down.
template <typename IntType>
static constexpr IntType Replicate(IntType val, u32 num_bits, u32 to_bit) {
    if (num_bits == 0 || to_bit == 0) {
        return 0;
    }
    const IntType v = val & static_cast<IntType>((1 << num_bits) - 1);
    IntType res = v;
    u32 reslen = num_bits;
    while (reslen < to_bit) {
        u32 comp = 0;
        if (num_bits > to_bit - reslen) {
            u32 newshift = to_bit - reslen;
            comp = num_bits - newshift;
            num_bits = newshift;
        }
        res = static_cast<IntType>(res << num_bits);
        res = static_cast<IntType>(res | (v >> comp));
        reslen += num_bits;
    }
    return res;
}

static constexpr std::size_t NumReplicateEntries(u32 num_bits) {
    return std::size_t(1) << num_bits;
}

template <typename IntType, u32 num_bits, u32 to_bit>
static constexpr auto MakeReplicateTable() {
    std::array<IntType, NumReplicateEntries(num_bits)> table{};
    for (IntType value = 0; value < static_cast<IntType>(std::size(table)); ++value) {
        table[value] = Replicate(value, num_bits, to_bit);
    }
    return table;
}

static constexpr auto REPLICATE_BYTE_TO_16_TABLE = MakeReplicateTable<u32, 8, 16>();
static constexpr u32 ReplicateByteTo16(std::size_t value) {
    return REPLICATE_BYTE_TO_16_TABLE[value];
}

static constexpr auto REPLICATE_BIT_TO_7_TABLE = MakeReplicateTable<u32, 1, 7>();
static constexpr u32 ReplicateBitTo7(std::size_t value) {
    return REPLICATE_BIT_TO_7_TABLE[value];
}

static constexpr auto REPLICATE_BIT_TO_9_TABLE = MakeReplicateTable<u32, 1, 9>();
static constexpr u32 ReplicateBitTo9(std::size_t value) {
    return REPLICATE_BIT_TO_9_TABLE[value];
}

static constexpr auto REPLICATE_1_BIT_TO_8_TABLE = MakeReplicateTable<u32, 1, 8>();
static constexpr auto REPLICATE_2_BIT_TO_8_TABLE = MakeReplicateTable<u32, 2, 8>();
static constexpr auto REPLICATE_3_BIT_TO_8_TABLE = MakeReplicateTable<u32, 3, 8>();
static constexpr auto REPLICATE_4_BIT_TO_8_TABLE = MakeReplicateTable<u32, 4, 8>();
static constexpr auto REPLICATE_5_BIT_TO_8_TABLE = MakeReplicateTable<u32, 5, 8>();
static constexpr auto REPLICATE_6_BIT_TO_8_TABLE = MakeReplicateTable<u32, 6, 8>();
static constexpr auto REPLICATE_7_BIT_TO_8_TABLE = MakeReplicateTable<u32, 7, 8>();
static constexpr auto REPLICATE_8_BIT_TO_8_TABLE = MakeReplicateTable<u32, 8, 8>();
/// Use a precompiled table with the most common usages, if it's not in the expected range, fallback
/// to the runtime implementation
static constexpr u32 FastReplicateTo8(u32 value, u32 num_bits) {
    switch (num_bits) {
    case 1:
        return REPLICATE_1_BIT_TO_8_TABLE[value];
    case 2:
        return REPLICATE_2_BIT_TO_8_TABLE[value];
    case 3:
        return REPLICATE_3_BIT_TO_8_TABLE[value];
    case 4:
        return REPLICATE_4_BIT_TO_8_TABLE[value];
    case 5:
        return REPLICATE_5_BIT_TO_8_TABLE[value];
    case 6:
        return REPLICATE_6_BIT_TO_8_TABLE[value];
    case 7:
        return REPLICATE_7_BIT_TO_8_TABLE[value];
    case 8:
        return REPLICATE_8_BIT_TO_8_TABLE[value];
    default:
        return Replicate(value, num_bits, 8);
    }
}

static constexpr auto REPLICATE_1_BIT_TO_6_TABLE = MakeReplicateTable<u32, 1, 6>();
static constexpr auto REPLICATE_2_BIT_TO_6_TABLE = MakeReplicateTable<u32, 2, 6>();
static constexpr auto REPLICATE_3_BIT_TO_6_TABLE = MakeReplicateTable<u32, 3, 6>();
static constexpr auto REPLICATE_4_BIT_TO_6_TABLE = MakeReplicateTable<u32, 4, 6>();
static constexpr auto REPLICATE_5_BIT_TO_6_TABLE = MakeReplicateTable<u32, 5, 6>();
static constexpr u32 FastReplicateTo6(u32 value, u32 num_bits) {
    switch (num_bits) {
    case 1:
        return REPLICATE_1_BIT_TO_6_TABLE[value];
    case 2:
        return REPLICATE_2_BIT_TO_6_TABLE[value];
    case 3:
        return REPLICATE_3_BIT_TO_6_TABLE[value];
    case 4:
        return REPLICATE_4_BIT_TO_6_TABLE[value];
    case 5:
        return REPLICATE_5_BIT_TO_6_TABLE[value];
    default:
        return Replicate(value, num_bits, 6);
    }
}

class Pixel {
protected:
    using ChannelType = s16;
    u8 m_BitDepth[4] = {8, 8, 8, 8};
    s16 color[4] = {};

public:
    Pixel() = default;
    Pixel(u32 a, u32 r, u32 g, u32 b, u32 bitDepth = 8)
        : m_BitDepth{u8(bitDepth), u8(bitDepth), u8(bitDepth), u8(bitDepth)},
          color{static_cast<ChannelType>(a), static_cast<ChannelType>(r),
                static_cast<ChannelType>(g), static_cast<ChannelType>(b)} {}

    // Changes the depth of each pixel. This scales the values to
    // the appropriate bit depth by either truncating the least
    // significant bits when going from larger to smaller bit depth
    // or by repeating the most significant bits when going from
    // smaller to larger bit depths.
    void ChangeBitDepth() {
        for (u32 i = 0; i < 4; i++) {
            Component(i) = ChangeBitDepth(Component(i), m_BitDepth[i]);
            m_BitDepth[i] = 8;
        }
    }

    template <typename IntType>
    static float ConvertChannelToFloat(IntType channel, u8 bitDepth) {
        float denominator = static_cast<float>((1 << bitDepth) - 1);
        return static_cast<float>(channel) / denominator;
    }

    // Changes the bit depth of a single component. See the comment
    // above for how we do this.
    static ChannelType ChangeBitDepth(Pixel::ChannelType val, u8 oldDepth) {
        assert(oldDepth <= 8);

        if (oldDepth == 8) {
            // Do nothing
            return val;
        } else if (oldDepth == 0) {
            return static_cast<ChannelType>((1 << 8) - 1);
        } else if (8 > oldDepth) {
            return static_cast<ChannelType>(FastReplicateTo8(static_cast<u32>(val), oldDepth));
        } else {
            // oldDepth > newDepth
            const u8 bitsWasted = static_cast<u8>(oldDepth - 8);
            u16 v = static_cast<u16>(val);
            v = static_cast<u16>((v + (1 << (bitsWasted - 1))) >> bitsWasted);
            v = ::std::min<u16>(::std::max<u16>(0, v), static_cast<u16>((1 << 8) - 1));
            return static_cast<u8>(v);
        }

        assert(false && "We shouldn't get here.");
        return 0;
    }

    const ChannelType& A() const {
        return color[0];
    }
    ChannelType& A() {
        return color[0];
    }
    const ChannelType& R() const {
        return color[1];
    }
    ChannelType& R() {
        return color[1];
    }
    const ChannelType& G() const {
        return color[2];
    }
    ChannelType& G() {
        return color[2];
    }
    const ChannelType& B() const {
        return color[3];
    }
    ChannelType& B() {
        return color[3];
    }
    const ChannelType& Component(u32 idx) const {
        return color[idx];
    }
    ChannelType& Component(u32 idx) {
        return color[idx];
    }

    void GetBitDepth(u8 (&outDepth)[4]) const {
        for (s32 i = 0; i < 4; i++) {
            outDepth[i] = m_BitDepth[i];
        }
    }

    // Take all of the components, transform them to their 8-bit variants,
    // and then pack each channel into an R8G8B8A8 32-bit integer. We assume
    // that the architecture is little-endian, so the alpha channel will end
    // up in the most-significant byte.
    u32 Pack() const {
        Pixel eightBit(*this);
        eightBit.ChangeBitDepth();

        u32 r = 0;
        r |= eightBit.A();
        r <<= 8;
        r |= eightBit.B();
        r <<= 8;
        r |= eightBit.G();
        r <<= 8;
        r |= eightBit.R();
        return r;
    }

    // Clamps the pixel to the range [0,255]
    void ClampByte() {
        for (u32 i = 0; i < 4; i++) {
            color[i] = (color[i] < 0) ? 0 : ((color[i] > 255) ? 255 : color[i]);
        }
    }

    void MakeOpaque() {
        A() = 255;
    }
};

static void DecodeColorValues(u32* out, std::span<u8> data, const u32* modes, const u32 nPartitions,
                              const u32 nBitsForColorData) {
    // First figure out how many color values we have
    u32 nValues = 0;
    for (u32 i = 0; i < nPartitions; i++) {
        nValues += ((modes[i] >> 2) + 1) << 1;
    }

    // Then based on the number of values and the remaining number of bits,
    // figure out the max value for each of them...
    u32 range = 256;
    while (--range > 0) {
        IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[range];
        u32 bitLength = val.GetBitLength(nValues);
        if (bitLength <= nBitsForColorData) {
            // Find the smallest possible range that matches the given encoding
            while (--range > 0) {
                IntegerEncodedValue newval = ASTC_ENCODINGS_VALUES[range];
                if (!newval.MatchesEncoding(val)) {
                    break;
                }
            }

            // Return to last matching range.
            range++;
            break;
        }
    }

    // We now have enough to decode our integer sequence.
    IntegerEncodedVector decodedColorValues;

    InputBitStream colorStream(data, 0);
    DecodeIntegerSequence(decodedColorValues, colorStream, range, nValues);

    // Once we have the decoded values, we need to dequantize them to the 0-255 range
    // This procedure is outlined in ASTC spec C.2.13
    u32 outIdx = 0;
    for (auto itr = decodedColorValues.begin(); itr != decodedColorValues.end(); ++itr) {
        // Have we already decoded all that we need?
        if (outIdx >= nValues) {
            break;
        }

        const IntegerEncodedValue& val = *itr;
        u32 bitlen = val.num_bits;
        u32 bitval = val.bit_value;

        assert(bitlen >= 1);

        u32 A = 0, B = 0, C = 0, D = 0;
        // A is just the lsb replicated 9 times.
        A = ReplicateBitTo9(bitval & 1);

        switch (val.encoding) {
        // Replicate bits
        case IntegerEncoding::JustBits:
            out[outIdx++] = FastReplicateTo8(bitval, bitlen);
            break;

        // Use algorithm in C.2.13
        case IntegerEncoding::Trit: {

            D = val.trit_value;

            switch (bitlen) {
            case 1: {
                C = 204;
            } break;

            case 2: {
                C = 93;
                // B = b000b0bb0
                u32 b = (bitval >> 1) & 1;
                B = (b << 8) | (b << 4) | (b << 2) | (b << 1);
            } break;

            case 3: {
                C = 44;
                // B = cb000cbcb
                u32 cb = (bitval >> 1) & 3;
                B = (cb << 7) | (cb << 2) | cb;
            } break;

            case 4: {
                C = 22;
                // B = dcb000dcb
                u32 dcb = (bitval >> 1) & 7;
                B = (dcb << 6) | dcb;
            } break;

            case 5: {
                C = 11;
                // B = edcb000ed
                u32 edcb = (bitval >> 1) & 0xF;
                B = (edcb << 5) | (edcb >> 2);
            } break;

            case 6: {
                C = 5;
                // B = fedcb000f
                u32 fedcb = (bitval >> 1) & 0x1F;
                B = (fedcb << 4) | (fedcb >> 4);
            } break;

            default:
                assert(false && "Unsupported trit encoding for color values!");
                break;
            } // switch(bitlen)
        }     // case IntegerEncoding::Trit
        break;

        case IntegerEncoding::Quint: {

            D = val.quint_value;

            switch (bitlen) {
            case 1: {
                C = 113;
            } break;

            case 2: {
                C = 54;
                // B = b0000bb00
                u32 b = (bitval >> 1) & 1;
                B = (b << 8) | (b << 3) | (b << 2);
            } break;

            case 3: {
                C = 26;
                // B = cb0000cbc
                u32 cb = (bitval >> 1) & 3;
                B = (cb << 7) | (cb << 1) | (cb >> 1);
            } break;

            case 4: {
                C = 13;
                // B = dcb0000dc
                u32 dcb = (bitval >> 1) & 7;
                B = (dcb << 6) | (dcb >> 1);
            } break;

            case 5: {
                C = 6;
                // B = edcb0000e
                u32 edcb = (bitval >> 1) & 0xF;
                B = (edcb << 5) | (edcb >> 3);
            } break;

            default:
                assert(false && "Unsupported quint encoding for color values!");
                break;
            } // switch(bitlen)
        }     // case IntegerEncoding::Quint
        break;
        } // switch(val.encoding)

        if (val.encoding != IntegerEncoding::JustBits) {
            u32 T = D * C + B;
            T ^= A;
            T = (A & 0x80) | (T >> 2);
            out[outIdx++] = T;
        }
    }

    // Make sure that each of our values is in the proper range...
    for (u32 i = 0; i < nValues; i++) {
        assert(out[i] <= 255);
    }
}

static constexpr u32 UnquantizeTexelWeight(const IntegerEncodedValue& val) {
    u32 bitval = val.bit_value;
    u32 bitlen = val.num_bits;

    u32 A = ReplicateBitTo7(bitval & 1);
    u32 B = 0, C = 0, D = 0;

    u32 result = 0;
    switch (val.encoding) {
    case IntegerEncoding::JustBits:
        result = FastReplicateTo6(bitval, bitlen);
        break;

    case IntegerEncoding::Trit: {
        D = val.trit_value;
        assert(D < 3);

        switch (bitlen) {
        case 0: {
            u32 results[3] = {0, 32, 63};
            result = results[D];
        } break;

        case 1: {
            C = 50;
        } break;

        case 2: {
            C = 23;
            u32 b = (bitval >> 1) & 1;
            B = (b << 6) | (b << 2) | b;
        } break;

        case 3: {
            C = 11;
            u32 cb = (bitval >> 1) & 3;
            B = (cb << 5) | cb;
        } break;

        default:
            assert(false && "Invalid trit encoding for texel weight");
            break;
        }
    } break;

    case IntegerEncoding::Quint: {
        D = val.quint_value;
        assert(D < 5);

        switch (bitlen) {
        case 0: {
            u32 results[5] = {0, 16, 32, 47, 63};
            result = results[D];
        } break;

        case 1: {
            C = 28;
        } break;

        case 2: {
            C = 13;
            u32 b = (bitval >> 1) & 1;
            B = (b << 6) | (b << 1);
        } break;

        default:
            assert(false && "Invalid quint encoding for texel weight");
            break;
        }
    } break;
    }

    if (val.encoding != IntegerEncoding::JustBits && bitlen > 0) {
        // Decode the value...
        result = D * C + B;
        result ^= A;
        result = (A & 0x20) | (result >> 2);
    }

    assert(result < 64);

    // Change from [0,63] to [0,64]
    if (result > 32) {
        result += 1;
    }

    return result;
}

static void UnquantizeTexelWeights(u32 out[2][144], const IntegerEncodedVector& weights,
                                   const TexelWeightParams& params, const u32 blockWidth,
                                   const u32 blockHeight) {
    u32 weightIdx = 0;
    u32 unquantized[2][144];

    for (auto itr = weights.begin(); itr != weights.end(); ++itr) {
        unquantized[0][weightIdx] = UnquantizeTexelWeight(*itr);

        if (params.m_bDualPlane) {
            ++itr;
            unquantized[1][weightIdx] = UnquantizeTexelWeight(*itr);
            if (itr == weights.end()) {
                break;
            }
        }

        if (++weightIdx >= (params.m_Width * params.m_Height))
            break;
    }

    // Do infill if necessary (Section C.2.18) ...
    u32 Ds = (1024 + (blockWidth / 2)) / (blockWidth - 1);
    u32 Dt = (1024 + (blockHeight / 2)) / (blockHeight - 1);

    const u32 kPlaneScale = params.m_bDualPlane ? 2U : 1U;
    for (u32 plane = 0; plane < kPlaneScale; plane++)
        for (u32 t = 0; t < blockHeight; t++)
            for (u32 s = 0; s < blockWidth; s++) {
                u32 cs = Ds * s;
                u32 ct = Dt * t;

                u32 gs = (cs * (params.m_Width - 1) + 32) >> 6;
                u32 gt = (ct * (params.m_Height - 1) + 32) >> 6;

                u32 js = gs >> 4;
                u32 fs = gs & 0xF;

                u32 jt = gt >> 4;
                u32 ft = gt & 0x0F;

                u32 w11 = (fs * ft + 8) >> 4;
                u32 w10 = ft - w11;
                u32 w01 = fs - w11;
                u32 w00 = 16 - fs - ft + w11;

                u32 v0 = js + jt * params.m_Width;

#define FIND_TEXEL(tidx, bidx)                                                                     \
    u32 p##bidx = 0;                                                                               \
    do {                                                                                           \
        if ((tidx) < (params.m_Width * params.m_Height)) {                                         \
            p##bidx = unquantized[plane][(tidx)];                                                  \
        }                                                                                          \
    } while (0)

                FIND_TEXEL(v0, 00);
                FIND_TEXEL(v0 + 1, 01);
                FIND_TEXEL(v0 + params.m_Width, 10);
                FIND_TEXEL(v0 + params.m_Width + 1, 11);

#undef FIND_TEXEL

                out[plane][t * blockWidth + s] =
                    (p00 * w00 + p01 * w01 + p10 * w10 + p11 * w11 + 8) >> 4;
            }
}

// Transfers a bit as described in C.2.14
static inline void BitTransferSigned(int& a, int& b) {
    b >>= 1;
    b |= a & 0x80;
    a >>= 1;
    a &= 0x3F;
    if (a & 0x20)
        a -= 0x40;
}

// Adds more precision to the blue channel as described
// in C.2.14
static inline Pixel BlueContract(s32 a, s32 r, s32 g, s32 b) {
    return Pixel(static_cast<s16>(a), static_cast<s16>((r + b) >> 1),
                 static_cast<s16>((g + b) >> 1), static_cast<s16>(b));
}

// Partition selection functions as specified in
// C.2.21
static inline u32 hash52(u32 p) {
    p ^= p >> 15;
    p -= p << 17;
    p += p << 7;
    p += p << 4;
    p ^= p >> 5;
    p += p << 16;
    p ^= p >> 7;
    p ^= p >> 3;
    p ^= p << 6;
    p ^= p >> 17;
    return p;
}

static u32 SelectPartition(s32 seed, s32 x, s32 y, s32 z, s32 partitionCount, s32 smallBlock) {
    if (1 == partitionCount)
        return 0;

    if (smallBlock) {
        x <<= 1;
        y <<= 1;
        z <<= 1;
    }

    seed += (partitionCount - 1) * 1024;

    u32 rnum = hash52(static_cast<u32>(seed));
    u8 seed1 = static_cast<u8>(rnum & 0xF);
    u8 seed2 = static_cast<u8>((rnum >> 4) & 0xF);
    u8 seed3 = static_cast<u8>((rnum >> 8) & 0xF);
    u8 seed4 = static_cast<u8>((rnum >> 12) & 0xF);
    u8 seed5 = static_cast<u8>((rnum >> 16) & 0xF);
    u8 seed6 = static_cast<u8>((rnum >> 20) & 0xF);
    u8 seed7 = static_cast<u8>((rnum >> 24) & 0xF);
    u8 seed8 = static_cast<u8>((rnum >> 28) & 0xF);
    u8 seed9 = static_cast<u8>((rnum >> 18) & 0xF);
    u8 seed10 = static_cast<u8>((rnum >> 22) & 0xF);
    u8 seed11 = static_cast<u8>((rnum >> 26) & 0xF);
    u8 seed12 = static_cast<u8>(((rnum >> 30) | (rnum << 2)) & 0xF);

    seed1 = static_cast<u8>(seed1 * seed1);
    seed2 = static_cast<u8>(seed2 * seed2);
    seed3 = static_cast<u8>(seed3 * seed3);
    seed4 = static_cast<u8>(seed4 * seed4);
    seed5 = static_cast<u8>(seed5 * seed5);
    seed6 = static_cast<u8>(seed6 * seed6);
    seed7 = static_cast<u8>(seed7 * seed7);
    seed8 = static_cast<u8>(seed8 * seed8);
    seed9 = static_cast<u8>(seed9 * seed9);
    seed10 = static_cast<u8>(seed10 * seed10);
    seed11 = static_cast<u8>(seed11 * seed11);
    seed12 = static_cast<u8>(seed12 * seed12);

    s32 sh1, sh2, sh3;
    if (seed & 1) {
        sh1 = (seed & 2) ? 4 : 5;
        sh2 = (partitionCount == 3) ? 6 : 5;
    } else {
        sh1 = (partitionCount == 3) ? 6 : 5;
        sh2 = (seed & 2) ? 4 : 5;
    }
    sh3 = (seed & 0x10) ? sh1 : sh2;

    seed1 = static_cast<u8>(seed1 >> sh1);
    seed2 = static_cast<u8>(seed2 >> sh2);
    seed3 = static_cast<u8>(seed3 >> sh1);
    seed4 = static_cast<u8>(seed4 >> sh2);
    seed5 = static_cast<u8>(seed5 >> sh1);
    seed6 = static_cast<u8>(seed6 >> sh2);
    seed7 = static_cast<u8>(seed7 >> sh1);
    seed8 = static_cast<u8>(seed8 >> sh2);
    seed9 = static_cast<u8>(seed9 >> sh3);
    seed10 = static_cast<u8>(seed10 >> sh3);
    seed11 = static_cast<u8>(seed11 >> sh3);
    seed12 = static_cast<u8>(seed12 >> sh3);

    s32 a = seed1 * x + seed2 * y + seed11 * z + (rnum >> 14);
    s32 b = seed3 * x + seed4 * y + seed12 * z + (rnum >> 10);
    s32 c = seed5 * x + seed6 * y + seed9 * z + (rnum >> 6);
    s32 d = seed7 * x + seed8 * y + seed10 * z + (rnum >> 2);

    a &= 0x3F;
    b &= 0x3F;
    c &= 0x3F;
    d &= 0x3F;

    if (partitionCount < 4)
        d = 0;
    if (partitionCount < 3)
        c = 0;

    if (a >= b && a >= c && a >= d)
        return 0;
    else if (b >= c && b >= d)
        return 1;
    else if (c >= d)
        return 2;
    return 3;
}

static inline u32 Select2DPartition(s32 seed, s32 x, s32 y, s32 partitionCount, s32 smallBlock) {
    return SelectPartition(seed, x, y, 0, partitionCount, smallBlock);
}

static constexpr bool IsHDRColorEndpointMode(u32 cem) {
    switch (cem) {
    case 2:
    case 3:
    case 7:
    case 11:
    case 14:
    case 15:
        return true;
    default:
        return false;
    }
}

static constexpr s32 SignExtend(s32 value, u32 nbits) {
    const s32 sign_bit = 1 << (nbits - 1);
    return (value ^ sign_bit) - sign_bit;
}

struct HDREndpointRGB {
    s32 r0, g0, b0;
    s32 r1, g1, b1;
};

static void DecodeHDREndpointMode7(u32 v0, u32 v1, u32 v2, u32 v3, s32& r0, s32& g0, s32& b0,
                                    s32& r1, s32& g1, s32& b1) {
    const u32 modeval = ((v0 & 0xC0) >> 6) | ((v1 & 0x80) >> 5) | ((v2 & 0x80) >> 4);

    u32 majcomp;
    u32 mode;
    if ((modeval & 0xC) != 0xC) {
        majcomp = modeval >> 2;
        mode = modeval & 3;
    } else if (modeval != 0xF) {
        majcomp = modeval & 3;
        mode = 4;
    } else {
        majcomp = 0;
        mode = 5;
    }

    s32 red = static_cast<s32>(v0 & 0x3f);
    s32 green = static_cast<s32>(v1 & 0x1f);
    s32 blue = static_cast<s32>(v2 & 0x1f);
    s32 scale = static_cast<s32>(v3 & 0x1f);

    const u32 x0 = (v1 >> 6) & 1;
    const u32 x1 = (v1 >> 5) & 1;
    const u32 x2 = (v2 >> 6) & 1;
    const u32 x3 = (v2 >> 5) & 1;
    const u32 x4 = (v3 >> 7) & 1;
    const u32 x5 = (v3 >> 6) & 1;
    const u32 x6 = (v3 >> 5) & 1;

    const u32 ohm = 1u << mode;
    if (ohm & 0x30)
        green |= static_cast<s32>(x0 << 6);
    if (ohm & 0x3A)
        green |= static_cast<s32>(x1 << 5);
    if (ohm & 0x30)
        blue |= static_cast<s32>(x2 << 6);
    if (ohm & 0x3A)
        blue |= static_cast<s32>(x3 << 5);
    if (ohm & 0x3D)
        scale |= static_cast<s32>(x6 << 5);
    if (ohm & 0x2D)
        scale |= static_cast<s32>(x5 << 6);
    if (ohm & 0x04)
        scale |= static_cast<s32>(x4 << 7);
    if (ohm & 0x3B)
        red |= static_cast<s32>(x4 << 6);
    if (ohm & 0x04)
        red |= static_cast<s32>(x3 << 6);
    if (ohm & 0x10)
        red |= static_cast<s32>(x5 << 7);
    if (ohm & 0x0F)
        red |= static_cast<s32>(x2 << 7);
    if (ohm & 0x05)
        red |= static_cast<s32>(x1 << 8);
    if (ohm & 0x0A)
        red |= static_cast<s32>(x0 << 8);
    if (ohm & 0x05)
        red |= static_cast<s32>(x0 << 9);
    if (ohm & 0x02)
        red |= static_cast<s32>(x6 << 9);
    if (ohm & 0x01)
        red |= static_cast<s32>(x3 << 10);
    if (ohm & 0x02)
        red |= static_cast<s32>(x5 << 10);

    static constexpr int shamts[6] = {1, 1, 2, 3, 4, 5};
    const s32 shamt = shamts[mode];
    red <<= shamt;
    green <<= shamt;
    blue <<= shamt;
    scale <<= shamt;

    if (mode != 5) {
        green = red - green;
        blue = red - blue;
    }

    if (majcomp == 1)
        std::swap(red, green);
    if (majcomp == 2)
        std::swap(red, blue);

    r1 = std::clamp(red, 0, 0xFFF);
    g1 = std::clamp(green, 0, 0xFFF);
    b1 = std::clamp(blue, 0, 0xFFF);

    r0 = std::clamp(red - scale, 0, 0xFFF);
    g0 = std::clamp(green - scale, 0, 0xFFF);
    b0 = std::clamp(blue - scale, 0, 0xFFF);
}

static HDREndpointRGB DecodeHDREndpointMode11(u32 v0, u32 v1, u32 v2, u32 v3, u32 v4, u32 v5) {
    const u32 majcomp = ((v4 & 0x80) >> 7) | ((v5 & 0x80) >> 6);
    if (majcomp == 3) {
        HDREndpointRGB result;
        result.r0 = static_cast<s32>(v0 << 4);
        result.g0 = static_cast<s32>(v2 << 4);
        result.b0 = static_cast<s32>((v4 & 0x7f) << 5);
        result.r1 = static_cast<s32>(v1 << 4);
        result.g1 = static_cast<s32>(v3 << 4);
        result.b1 = static_cast<s32>((v5 & 0x7f) << 5);
        return result;
    }

    const u32 mode = ((v1 & 0x80) >> 7) | ((v2 & 0x80) >> 6) | ((v3 & 0x80) >> 5);
    s32 va = static_cast<s32>(v0 | ((v1 & 0x40) << 2));
    s32 vb0 = static_cast<s32>(v2 & 0x3f);
    s32 vb1 = static_cast<s32>(v3 & 0x3f);
    s32 vc = static_cast<s32>(v1 & 0x3f);
    s32 vd0 = static_cast<s32>(v4 & 0x7f);
    s32 vd1 = static_cast<s32>(v5 & 0x7f);

    static constexpr int dbitstab[8] = {7, 6, 7, 6, 5, 6, 5, 6};
    vd0 = SignExtend(vd0, dbitstab[mode]);
    vd1 = SignExtend(vd1, dbitstab[mode]);

    const u32 x0 = (v2 >> 6) & 1;
    const u32 x1 = (v3 >> 6) & 1;
    const u32 x2 = (v4 >> 6) & 1;
    const u32 x3 = (v5 >> 6) & 1;
    const u32 x4 = (v4 >> 5) & 1;
    const u32 x5 = (v5 >> 5) & 1;

    const u32 ohm = 1u << mode;
    if (ohm & 0xA4)
        va |= static_cast<s32>(x0 << 9);
    if (ohm & 0x08)
        va |= static_cast<s32>(x2 << 9);
    if (ohm & 0x50)
        va |= static_cast<s32>(x4 << 9);
    if (ohm & 0x50)
        va |= static_cast<s32>(x5 << 10);
    if (ohm & 0xA0)
        va |= static_cast<s32>(x1 << 10);
    if (ohm & 0xC0)
        va |= static_cast<s32>(x2 << 11);
    if (ohm & 0x04)
        vc |= static_cast<s32>(x1 << 6);
    if (ohm & 0xE8)
        vc |= static_cast<s32>(x3 << 6);
    if (ohm & 0x20)
        vc |= static_cast<s32>(x2 << 7);
    if (ohm & 0x5B)
        vb0 |= static_cast<s32>(x0 << 6);
    if (ohm & 0x5B)
        vb1 |= static_cast<s32>(x1 << 6);
    if (ohm & 0x12)
        vb0 |= static_cast<s32>(x2 << 7);
    if (ohm & 0x12)
        vb1 |= static_cast<s32>(x3 << 7);

    const s32 shamt = (static_cast<s32>(mode) >> 1) ^ 3;
    va <<= shamt;
    vb0 <<= shamt;
    vb1 <<= shamt;
    vc <<= shamt;
    vd0 <<= shamt;
    vd1 <<= shamt;

    HDREndpointRGB result;
    result.r1 = std::clamp(va, 0, 0xFFF);
    result.g1 = std::clamp(va - vb0, 0, 0xFFF);
    result.b1 = std::clamp(va - vb1, 0, 0xFFF);

    result.r0 = std::clamp(va - vc, 0, 0xFFF);
    result.g0 = std::clamp(va - vb0 - vc - vd0, 0, 0xFFF);
    result.b0 = std::clamp(va - vb1 - vc - vd1, 0, 0xFFF);

    if (majcomp == 1) {
        std::swap(result.r0, result.g0);
        std::swap(result.r1, result.g1);
    } else if (majcomp == 2) {
        std::swap(result.r0, result.b0);
        std::swap(result.r1, result.b1);
    }
    return result;
}

// Section C.2.14
static void ComputeEndpoints(Pixel& ep1, Pixel& ep2, const u32*& colorValues,
                             u32 colorEndpointMode) {
#define READ_UINT_VALUES(N)                                                                        \
    u32 v[N];                                                                                      \
    for (u32 i = 0; i < N; i++) {                                                                  \
        v[i] = *(colorValues++);                                                                   \
    }

#define READ_INT_VALUES(N)                                                                         \
    s32 v[N];                                                                                      \
    for (u32 i = 0; i < N; i++) {                                                                  \
        v[i] = static_cast<int>(*(colorValues++));                                                 \
    }

    switch (colorEndpointMode) {
    case 0: {
        READ_UINT_VALUES(2)
        ep1 = Pixel(0xFF, v[0], v[0], v[0]);
        ep2 = Pixel(0xFF, v[1], v[1], v[1]);
    } break;

    case 1: {
        READ_UINT_VALUES(2)
        u32 L0 = (v[0] >> 2) | (v[1] & 0xC0);
        u32 L1 = (std::min)(L0 + (v[1] & 0x3F), 0xFFU);
        ep1 = Pixel(0xFF, L0, L0, L0);
        ep2 = Pixel(0xFF, L1, L1, L1);
    } break;

    case 4: {
        READ_UINT_VALUES(4)
        ep1 = Pixel(v[2], v[0], v[0], v[0]);
        ep2 = Pixel(v[3], v[1], v[1], v[1]);
    } break;

    case 5: {
        READ_INT_VALUES(4)
        BitTransferSigned(v[1], v[0]);
        BitTransferSigned(v[3], v[2]);
        ep1 = Pixel(v[2], v[0], v[0], v[0]);
        ep2 = Pixel(v[2] + v[3], v[0] + v[1], v[0] + v[1], v[0] + v[1]);
        ep1.ClampByte();
        ep2.ClampByte();
    } break;

    case 6: {
        READ_UINT_VALUES(4)
        ep1 = Pixel(0xFF, v[0] * v[3] >> 8, v[1] * v[3] >> 8, v[2] * v[3] >> 8);
        ep2 = Pixel(0xFF, v[0], v[1], v[2]);
    } break;

    case 8: {
        READ_UINT_VALUES(6)
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            ep1 = Pixel(0xFF, v[0], v[2], v[4]);
            ep2 = Pixel(0xFF, v[1], v[3], v[5]);
        } else {
            ep1 = BlueContract(0xFF, v[1], v[3], v[5]);
            ep2 = BlueContract(0xFF, v[0], v[2], v[4]);
        }
    } break;

    case 9: {
        READ_INT_VALUES(6)
        BitTransferSigned(v[1], v[0]);
        BitTransferSigned(v[3], v[2]);
        BitTransferSigned(v[5], v[4]);
        if (v[1] + v[3] + v[5] >= 0) {
            ep1 = Pixel(0xFF, v[0], v[2], v[4]);
            ep2 = Pixel(0xFF, v[0] + v[1], v[2] + v[3], v[4] + v[5]);
        } else {
            ep1 = BlueContract(0xFF, v[0] + v[1], v[2] + v[3], v[4] + v[5]);
            ep2 = BlueContract(0xFF, v[0], v[2], v[4]);
        }
        ep1.ClampByte();
        ep2.ClampByte();
    } break;

    case 10: {
        READ_UINT_VALUES(6)
        ep1 = Pixel(v[4], v[0] * v[3] >> 8, v[1] * v[3] >> 8, v[2] * v[3] >> 8);
        ep2 = Pixel(v[5], v[0], v[1], v[2]);
    } break;

    case 12: {
        READ_UINT_VALUES(8)
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            ep1 = Pixel(v[6], v[0], v[2], v[4]);
            ep2 = Pixel(v[7], v[1], v[3], v[5]);
        } else {
            ep1 = BlueContract(v[7], v[1], v[3], v[5]);
            ep2 = BlueContract(v[6], v[0], v[2], v[4]);
        }
    } break;

    case 13: {
        READ_INT_VALUES(8)
        BitTransferSigned(v[1], v[0]);
        BitTransferSigned(v[3], v[2]);
        BitTransferSigned(v[5], v[4]);
        BitTransferSigned(v[7], v[6]);
        if (v[1] + v[3] + v[5] >= 0) {
            ep1 = Pixel(v[6], v[0], v[2], v[4]);
            ep2 = Pixel(v[7] + v[6], v[0] + v[1], v[2] + v[3], v[4] + v[5]);
        } else {
            ep1 = BlueContract(v[6] + v[7], v[0] + v[1], v[2] + v[3], v[4] + v[5]);
            ep2 = BlueContract(v[6], v[0], v[2], v[4]);
        }
        ep1.ClampByte();
        ep2.ClampByte();
    } break;

    case 2: {
        READ_UINT_VALUES(2)
        u32 y0, y1;
        if (v[1] >= v[0]) {
            y0 = v[0] << 4;
            y1 = v[1] << 4;
        } else {
            y0 = (v[1] << 4) + 8;
            y1 = (v[0] << 4) - 8;
        }
        ep1 = Pixel(0x780, y0, y0, y0);
        ep2 = Pixel(0x780, y1, y1, y1);
    } break;

    case 3: {
        READ_UINT_VALUES(2)
        u32 y0, d;
        if (v[0] & 0x80) {
            y0 = ((v[1] & 0xE0) << 4) | ((v[0] & 0x7F) << 2);
            d = (v[1] & 0x1F) << 2;
        } else {
            y0 = ((v[1] & 0xF0) << 4) | ((v[0] & 0x7F) << 1);
            d = (v[1] & 0x0F) << 1;
        }
        const u32 y1 = (std::min)(y0 + d, 0xFFFU);
        ep1 = Pixel(0x780, y0, y0, y0);
        ep2 = Pixel(0x780, y1, y1, y1);
    } break;

    case 7: {
        READ_UINT_VALUES(4)
        s32 r0, g0, b0, r1, g1, b1;
        DecodeHDREndpointMode7(v[0], v[1], v[2], v[3], r0, g0, b0, r1, g1, b1);
        ep1 = Pixel(0x780, r0, g0, b0);
        ep2 = Pixel(0x780, r1, g1, b1);
    } break;

    case 11: {
        READ_UINT_VALUES(6)
        const HDREndpointRGB rgb = DecodeHDREndpointMode11(v[0], v[1], v[2], v[3], v[4], v[5]);
        ep1 = Pixel(0x780, rgb.r0, rgb.g0, rgb.b0);
        ep2 = Pixel(0x780, rgb.r1, rgb.g1, rgb.b1);
    } break;

    case 14: {
        READ_UINT_VALUES(8)
        const HDREndpointRGB rgb = DecodeHDREndpointMode11(v[0], v[1], v[2], v[3], v[4], v[5]);
        ep1 = Pixel(v[6], rgb.r0, rgb.g0, rgb.b0);
        ep2 = Pixel(v[7], rgb.r1, rgb.g1, rgb.b1);
    } break;

    case 15: {
        READ_UINT_VALUES(8)
        const HDREndpointRGB rgb = DecodeHDREndpointMode11(v[0], v[1], v[2], v[3], v[4], v[5]);
        const u32 mode = ((v[6] >> 7) & 1) | ((v[7] >> 6) & 2);
        s32 a6 = static_cast<s32>(v[6] & 0x7F);
        s32 a7 = static_cast<s32>(v[7] & 0x7F);
        s32 alpha0, alpha1;
        if (mode == 3) {
            alpha0 = a6 << 5;
            alpha1 = a7 << 5;
        } else {
            a6 |= (a7 << (mode + 1)) & 0x780;
            a7 &= (0x3F >> mode);
            a7 ^= 0x20 >> mode;
            a7 -= 0x20 >> mode;
            a6 <<= (4 - mode);
            a7 <<= (4 - mode);
            a7 += a6;
            alpha0 = a6;
            alpha1 = std::clamp(a7, 0, 0xFFF);
        }
        ep1 = Pixel(alpha0, rgb.r0, rgb.g0, rgb.b0);
        ep2 = Pixel(alpha1, rgb.r1, rgb.g1, rgb.b1);
    } break;

    default:
        assert(false && "Unsupported color endpoint mode");
        break;
    }

#undef READ_UINT_VALUES
#undef READ_INT_VALUES
}

static void FillVoidExtentLDR(InputBitStream& strm, std::span<u32> outBuf, u32 blockWidth,
                              u32 blockHeight) {
    // Don't actually care about the void extent, just read the bits...
    for (s32 i = 0; i < 4; ++i) {
        strm.ReadBits<13>();
    }

    // Decode the RGBA components and renormalize them to the range [0, 255]
    u16 r = static_cast<u16>(strm.ReadBits<16>());
    u16 g = static_cast<u16>(strm.ReadBits<16>());
    u16 b = static_cast<u16>(strm.ReadBits<16>());
    u16 a = static_cast<u16>(strm.ReadBits<16>());

    u32 rgba = (r >> 8) | (g & 0xFF00) | (static_cast<u32>(b) & 0xFF00) << 8 |
               (static_cast<u32>(a) & 0xFF00) << 16;

    for (u32 j = 0; j < blockHeight; j++) {
        for (u32 i = 0; i < blockWidth; i++) {
            outBuf[j * blockWidth + i] = rgba;
        }
    }
}

static float HalfToFloat(u16 h) {
    const u32 sign = static_cast<u32>(h & 0x8000) << 16;
    u32 exp = (h & 0x7C00) >> 10;
    u32 mant = h & 0x3FF;
    u32 bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            s32 e = 127 - 15 + 1;
            while ((mant & 0x400) == 0) {
                mant <<= 1;
                --e;
            }
            mant &= 0x3FF;
            bits = sign | (static_cast<u32>(e) << 23) | (mant << 13);
        }
    } else if (exp == 0x1F) {
        bits = sign | 0x7F800000 | (mant << 13);
    } else {
        bits = sign | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    float result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

static u16 HalfToClampedByte(u16 half_bits) {
    const float value = HalfToFloat(half_bits);
    const float clamped = std::clamp(value, 0.0f, 1.0f);
    return static_cast<u16>(clamped * 255.0f + 0.5f);
}

static void FillError(std::span<u32> outBuf, u32 blockWidth, u32 blockHeight) {
    for (u32 j = 0; j < blockHeight; j++) {
        for (u32 i = 0; i < blockWidth; i++) {
            outBuf[j * blockWidth + i] = 0x00000000;
        }
    }
}

static void DecompressBlock(std::span<const u8, 16> inBuf, const u32 blockWidth,
                            const u32 blockHeight, std::span<u32, 12 * 12> outBuf) {
    InputBitStream strm(inBuf);
    TexelWeightParams weightParams = DecodeBlockInfo(strm);

    // Was there an error?
    if (weightParams.m_bError) {
        assert(false && "Invalid block mode");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_bVoidExtentLDR) {
        FillVoidExtentLDR(strm, outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_bVoidExtentHDR) {
        assert(false && "HDR void extent blocks are unsupported!");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_Width > blockWidth) {
        assert(false && "Texel weight grid width should be smaller than block width");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.m_Height > blockHeight) {
        assert(false && "Texel weight grid height should be smaller than block height");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    if (weightParams.GetNumWeightValues() > 64) {
        assert(false && "Too many weights in the weight grid");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    // Read num partitions
    u32 nPartitions = strm.ReadBits<2>() + 1;
    assert(nPartitions <= 4);

    if (nPartitions == 4 && weightParams.m_bDualPlane) {
        assert(false && "Dual plane mode is incompatible with four partition blocks");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }

    // Based on the number of partitions, read the color endpoint mode for
    // each partition.

    // Determine partitions, partition index, and color endpoint modes
    u32 planeIdx{UINT32_MAX};
    u32 partitionIndex{};
    u32 colorEndpointMode[4] = {0, 0, 0, 0};

    // Define color data.
    u8 colorEndpointData[16];
    memset(colorEndpointData, 0, sizeof(colorEndpointData));
    OutputBitStream colorEndpointStream(colorEndpointData, 16 * 8, 0);

    // Read extra config data...
    u32 baseCEM = 0;
    if (nPartitions == 1) {
        colorEndpointMode[0] = strm.ReadBits<4>();
        partitionIndex = 0;
    } else {
        partitionIndex = strm.ReadBits<10>();
        baseCEM = strm.ReadBits<6>();
    }
    u32 baseMode = (baseCEM & 3);

    // Remaining bits are color endpoint data...
    u32 nWeightBits = weightParams.GetPackedBitSize();
    if (nWeightBits < 24 || nWeightBits > 96) {
        assert(false && "Invalid weight bit count");
        FillError(outBuf, blockWidth, blockHeight);
        return;
    }
    s32 remainingBits = 128 - nWeightBits - static_cast<int>(strm.GetBitsRead());

    // Consider extra bits prior to texel data...
    u32 extraCEMbits = 0;
    if (baseMode) {
        switch (nPartitions) {
        case 2:
            extraCEMbits += 2;
            break;
        case 3:
            extraCEMbits += 5;
            break;
        case 4:
            extraCEMbits += 8;
            break;
        default:
            assert(false);
            break;
        }
    }
    remainingBits -= extraCEMbits;

    // Do we have a dual plane situation?
    u32 planeSelectorBits = 0;
    if (weightParams.m_bDualPlane) {
        planeSelectorBits = 2;
    }
    remainingBits -= planeSelectorBits;

    // Read color data...
    u32 colorDataBits = remainingBits;
    while (remainingBits > 0) {
        u32 nb = (std::min)(remainingBits, 8);
        u32 b = strm.ReadBits(nb);
        colorEndpointStream.WriteBits(b, nb);
        remainingBits -= 8;
    }

    // Read the plane selection bits
    planeIdx = strm.ReadBits(planeSelectorBits);

    // Read the rest of the CEM
    if (baseMode) {
        u32 extraCEM = strm.ReadBits(extraCEMbits);
        u32 CEM = (extraCEM << 6) | baseCEM;
        CEM >>= 2;

        bool C[4] = {0};
        for (u32 i = 0; i < nPartitions; i++) {
            C[i] = CEM & 1;
            CEM >>= 1;
        }

        u8 M[4] = {0};
        for (u32 i = 0; i < nPartitions; i++) {
            M[i] = CEM & 3;
            CEM >>= 2;
            assert(M[i] <= 3);
        }

        for (u32 i = 0; i < nPartitions; i++) {
            colorEndpointMode[i] = baseMode;
            if (!(C[i]))
                colorEndpointMode[i] -= 1;
            colorEndpointMode[i] <<= 2;
            colorEndpointMode[i] |= M[i];
        }
    } else if (nPartitions > 1) {
        u32 CEM = baseCEM >> 2;
        for (u32 i = 0; i < nPartitions; i++) {
            colorEndpointMode[i] = CEM;
        }
    }

    // Make sure everything up till here is sane.
    for (u32 i = 0; i < nPartitions; i++) {
        assert(colorEndpointMode[i] < 16);
    }
    assert(strm.GetBitsRead() + weightParams.GetPackedBitSize() == 128);

    // Decode both color data and texel weight data
    u32 colorValues[32]; // Four values, two endpoints, four maximum partitions
    DecodeColorValues(colorValues, colorEndpointData, colorEndpointMode, nPartitions,
                      colorDataBits);

    Pixel endpoints[4][2];
    const u32* colorValuesPtr = colorValues;
    for (u32 i = 0; i < nPartitions; i++) {
        ComputeEndpoints(endpoints[i][0], endpoints[i][1], colorValuesPtr, colorEndpointMode[i]);
    }

    // Read the texel weight data..
    std::array<u8, 16> texelWeightData;
    std::ranges::copy(inBuf, texelWeightData.begin());

    // Reverse everything
    for (u32 i = 0; i < 8; i++) {
// Taken from http://graphics.stanford.edu/~seander/bithacks.html#ReverseByteWith64Bits
#define REVERSE_BYTE(b) (((b)*0x80200802ULL) & 0x0884422110ULL) * 0x0101010101ULL >> 32
        u8 a = static_cast<u8>(REVERSE_BYTE(texelWeightData[i]));
        u8 b = static_cast<u8>(REVERSE_BYTE(texelWeightData[15 - i]));
#undef REVERSE_BYTE

        texelWeightData[i] = b;
        texelWeightData[15 - i] = a;
    }

    // Make sure that higher non-texel bits are set to zero
    const u32 clearByteStart = (weightParams.GetPackedBitSize() >> 3) + 1;
    if (clearByteStart > 0 && clearByteStart <= texelWeightData.size()) {
        texelWeightData[clearByteStart - 1] &=
            static_cast<u8>((1 << (weightParams.GetPackedBitSize() % 8)) - 1);
        std::memset(texelWeightData.data() + clearByteStart, 0,
                    (std::min)(16U - clearByteStart, 16U));
    }

    IntegerEncodedVector texelWeightValues;

    InputBitStream weightStream(texelWeightData);

    DecodeIntegerSequence(texelWeightValues, weightStream, weightParams.m_MaxWeight,
                          weightParams.GetNumWeightValues());

    // Blocks can be at most 12x12, so we can have as many as 144 weights
    u32 weights[2][144];
    UnquantizeTexelWeights(weights, texelWeightValues, weightParams, blockWidth, blockHeight);

    // Now that we have endpoints and weights, we can interpolate and generate
    // the proper decoding...
    // The endpoints don't change per texel: expand them once per partition and channel.
    struct ChannelEndpoints {
        u32 c0;
        u32 c1;
        bool is_hdr;
    };
    ChannelEndpoints channel_endpoints[4][4];
    for (u32 part = 0; part < nPartitions; part++) {
        for (u32 c = 0; c < 4; c++) {
            const u32 C0 = endpoints[part][0].Component(c);
            const u32 C1 = endpoints[part][1].Component(c);
            const bool is_hdr = IsHDRColorEndpointMode(colorEndpointMode[part]) &&
                                !(colorEndpointMode[part] == 14 && c == 0);
            channel_endpoints[part][c] =
                is_hdr ? ChannelEndpoints{C0 << 4, C1 << 4, true}
                       : ChannelEndpoints{ReplicateByteTo16(C0), ReplicateByteTo16(C1), false};
        }
    }
    // Pixel::Pack puts the components A, R, G, B at these bits.
    static constexpr u32 component_shift[4] = {24, 0, 8, 16};
    const bool small_block = (blockHeight * blockWidth) < 32;
    for (u32 j = 0; j < blockHeight; j++)
        for (u32 i = 0; i < blockWidth; i++) {
            const u32 partition = nPartitions == 1
                                      ? 0
                                      : Select2DPartition(partitionIndex, i, j, nPartitions,
                                                          small_block);
            assert(partition < nPartitions);

            u32 packed = 0;
            for (u32 c = 0; c < 4; c++) {
                const ChannelEndpoints& ep = channel_endpoints[partition][c];
                u32 plane = 0;
                if (weightParams.m_bDualPlane && (((planeIdx + 1) & 3) == c)) {
                    plane = 1;
                }
                const u32 weight = weights[plane][j * blockWidth + i];
                const u32 C = (ep.c0 * (64 - weight) + ep.c1 * weight + 32) / 64;

                u32 value;
                if (ep.is_hdr) {
                    const u32 E = (C & 0xF800) >> 11;
                    const u32 M = C & 0x7FF;
                    u32 Mt;
                    if (M < 512) {
                        Mt = 3 * M;
                    } else if (M >= 1536) {
                        Mt = 5 * M - 2048;
                    } else {
                        Mt = 4 * M - 512;
                    }
                    const u32 Cf = (E << 10) + (Mt >> 3);
                    const u16 half_bits = (Cf >= 0x7C00) ? u16{0x7BFF} : static_cast<u16>(Cf);
                    value = HalfToClampedByte(half_bits);
                } else {
                    // Exactly floor(255 * (C / 65536.0) + 0.5): C * 255 fits a double without
                    // rounding, so this integer form gives the same byte (65535 gives 255 too).
                    value = (C * 255 + 32768) >> 16;
                }
                packed |= (value & 0xFF) << component_shift[c];
            }

            outBuf[j * blockWidth + i] = packed;
        }
}

#ifdef ASTC_SSE41
// Fast path for LDR blocks. It returns false for every block it does not cover (void extents,
// HDR endpoints, reserved or malformed encodings), which then takes DecompressBlock. Both give
// the same bytes: whole trit and quint groups are read as there, including unused bits.
namespace FastLDR {

struct Mode {
    u8 width;
    u8 height;
    u8 weight_bits; // Total for both planes. Zero: not covered here.
    u8 count;       // Weights in both planes
    u8 max_weight;
    bool dual;
};

static std::array<Mode, 2048> MakeModes() {
    std::array<Mode, 2048> modes{};
    for (u32 i = 0; i < modes.size(); ++i) {
        const std::array<u8, 16> block{static_cast<u8>(i), static_cast<u8>(i >> 8)};
        InputBitStream strm(block);
        const TexelWeightParams params = DecodeBlockInfo(strm);
        if (params.m_bError || params.m_bVoidExtentLDR || params.m_bVoidExtentHDR ||
            params.GetNumWeightValues() > 64) {
            continue;
        }
        const u32 bits = params.GetPackedBitSize();
        if (bits < 24 || bits > 96) {
            continue;
        }
        modes[i] = {static_cast<u8>(params.m_Width),
                    static_cast<u8>(params.m_Height),
                    static_cast<u8>(bits),
                    static_cast<u8>(params.GetNumWeightValues()),
                    static_cast<u8>(params.m_MaxWeight),
                    params.m_bDualPlane};
    }
    return modes;
}
static const std::array<Mode, 2048> MODES = MakeModes();

// Five trits (two bits each) for every 8-bit group, ASTC C.2.12.
static constexpr std::array<u16, 256> TRITS = [] {
    std::array<u16, 256> table{};
    for (u32 T = 0; T < 256; ++T) {
        u32 t[5]{};
        u32 C = 0;
        if (((T >> 2) & 7) == 7) {
            C = ((T >> 5) << 2) | (T & 3);
            t[4] = t[3] = 2;
        } else {
            C = T & 0x1F;
            if (((T >> 5) & 3) == 3) {
                t[4] = 2;
                t[3] = T >> 7;
            } else {
                t[4] = T >> 7;
                t[3] = (T >> 5) & 3;
            }
        }
        const u32 c0 = C & 1, c1 = (C >> 1) & 1, c2 = (C >> 2) & 1, c3 = (C >> 3) & 1;
        if ((C & 3) == 3) {
            t[2] = 2;
            t[1] = (C >> 4) & 1;
            t[0] = (c3 << 1) | (c2 & ~c3);
        } else if (((C >> 2) & 3) == 3) {
            t[2] = 2;
            t[1] = 2;
            t[0] = C & 3;
        } else {
            t[2] = (C >> 4) & 1;
            t[1] = (C >> 2) & 3;
            t[0] = (c1 << 1) | (c0 & ~c1);
        }
        table[T] = static_cast<u16>(t[0] | (t[1] << 2) | (t[2] << 4) | (t[3] << 6) | (t[4] << 8));
    }
    return table;
}();

// Three quints (three bits each) for every 7-bit group.
static constexpr std::array<u16, 128> QUINTS = [] {
    std::array<u16, 128> table{};
    for (u32 Q = 0; Q < 128; ++Q) {
        u32 q[3]{};
        const u32 q0 = Q & 1, q3 = (Q >> 3) & 1, q4 = (Q >> 4) & 1;
        if (((Q >> 1) & 3) == 3 && ((Q >> 5) & 3) == 0) {
            q[0] = q[1] = 4;
            q[2] = (q0 << 2) | ((q4 & ~q0) << 1) | (q3 & ~q0);
        } else {
            u32 C = 0;
            if (((Q >> 1) & 3) == 3) {
                q[2] = 4;
                C = (((Q >> 3) & 3) << 3) | ((~(Q >> 5) & 3) << 1) | q0;
            } else {
                q[2] = (Q >> 5) & 3;
                C = Q & 0x1F;
            }
            if ((C & 7) == 5) {
                q[1] = 4;
                q[0] = (C >> 3) & 3;
            } else {
                q[1] = (C >> 3) & 3;
                q[0] = C & 7;
            }
        }
        table[Q] = static_cast<u16>(q[0] | (q[1] << 3) | (q[2] << 6));
    }
    return table;
}();

static constexpr u32 EncodingId(IntegerEncoding encoding, u32 bits) {
    return static_cast<u32>(encoding) * 9 + bits;
}

// Encoding of the endpoint values, by value count and available bits. Zero: none fits.
static constexpr u32 MaxColorValues = 18;
static constexpr auto COLOR_ENCODINGS = [] {
    std::array<std::array<u8, 112>, MaxColorValues + 1> table{};
    for (u32 range = 1; range < 256; ++range) {
        const IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[range];
        if (range > 1 && val.MatchesEncoding(ASTC_ENCODINGS_VALUES[range - 1])) {
            continue;
        }
        for (u32 n = 1; n <= MaxColorValues; ++n) {
            for (u32 bits = val.GetBitLength(n); bits < 112; ++bits) {
                table[n][bits] = static_cast<u8>(EncodingId(val.encoding, val.num_bits));
            }
        }
    }
    return table;
}();

// Unquantized endpoint for each encoding, indexed by (trit or quint << bits) | bits, C.2.13.
static constexpr auto COLOR_VALUES = [] {
    std::array<std::array<u8, 256>, 27> table{};
    constexpr u32 trit_c[7]{0, 204, 93, 44, 22, 11, 5};
    constexpr u32 quint_c[6]{0, 113, 54, 26, 13, 6};
    for (u32 bits = 1; bits <= 8; ++bits) {
        for (u32 m = 0; m < (1U << bits); ++m) {
            table[EncodingId(IntegerEncoding::JustBits, bits)][m] =
                static_cast<u8>(Replicate(m, bits, 8));
            const u32 A = (m & 1) ? 0x1FF : 0;
            const u32 x = m >> 1;
            if (bits <= 6) {
                constexpr auto b = [](u32 n, u32 v) -> u32 {
                    switch (n) {
                    case 2:
                        return (v << 8) | (v << 4) | (v << 2) | (v << 1);
                    case 3:
                        return (v << 7) | (v << 2) | v;
                    case 4:
                        return (v << 6) | v;
                    case 5:
                        return (v << 5) | (v >> 2);
                    case 6:
                        return (v << 4) | (v >> 4);
                    default:
                        return 0;
                    }
                };
                for (u32 d = 0; d < 3; ++d) {
                    const u32 T = (d * trit_c[bits] + b(bits, x)) ^ A;
                    table[EncodingId(IntegerEncoding::Trit, bits)][(d << bits) | m] =
                        static_cast<u8>((A & 0x80) | (T >> 2));
                }
            }
            if (bits <= 5) {
                constexpr auto b = [](u32 n, u32 v) -> u32 {
                    switch (n) {
                    case 2:
                        return (v << 8) | (v << 3) | (v << 2);
                    case 3:
                        return (v << 7) | (v << 1) | (v >> 1);
                    case 4:
                        return (v << 6) | (v >> 1);
                    case 5:
                        return (v << 5) | (v >> 3);
                    default:
                        return 0;
                    }
                };
                for (u32 d = 0; d < 5; ++d) {
                    const u32 T = (d * quint_c[bits] + b(bits, x)) ^ A;
                    table[EncodingId(IntegerEncoding::Quint, bits)][(d << bits) | m] =
                        static_cast<u8>((A & 0x80) | (T >> 2));
                }
            }
        }
    }
    return table;
}();

// Weights 0-64 by maximum weight, same index.
static constexpr auto WEIGHT_VALUES = [] {
    std::array<std::array<u8, 32>, 32> table{};
    for (const u32 max : {1, 2, 3, 4, 5, 7, 9, 11, 15, 19, 23, 31}) {
        IntegerEncodedValue val = ASTC_ENCODINGS_VALUES[max];
        for (u32 i = 0; i <= max; ++i) {
            val.bit_value = i & ((1U << val.num_bits) - 1);
            const u32 d = i >> val.num_bits;
            if (val.encoding == IntegerEncoding::Trit) {
                val.trit_value = d;
            } else {
                val.quint_value = d;
            }
            table[max][i] = static_cast<u8>(UnquantizeTexelWeight(val));
        }
    }
    return table;
}();

// Weight grid position for each texel of an axis, C.2.18: whole part and sixteenths.
struct Axis {
    alignas(16) std::array<u8, 16> index;
    alignas(16) std::array<u8, 16> fraction;
};
static constexpr auto AXES = [] {
    std::array<std::array<Axis, 13>, 13> table{};
    for (const u32 size : {4, 5, 6, 8, 10, 12}) {
        const u32 D = (1024 + size / 2) / (size - 1);
        for (u32 grid = 2; grid <= size; ++grid) {
            for (u32 i = 0; i < size; ++i) {
                const u32 g = (D * i * (grid - 1) + 32) >> 6;
                table[size][grid].index[i] = static_cast<u8>(g >> 4);
                table[size][grid].fraction[i] = static_cast<u8>(g & 0xF);
            }
        }
    }
    return table;
}();
// A grid as large as the block holds each texel's own weight.
static_assert([] {
    for (const u32 size : {4, 5, 6, 8, 10, 12}) {
        for (u32 i = 0; i < size; ++i) {
            if (AXES[size][size].index[i] != i || AXES[size][size].fraction[i] != 0) {
                return false;
            }
        }
    }
    return true;
}());

struct Bits128 {
    u64 lo;
    u64 hi;

    // 1 to 63 bits
    u64 Take(u32 n) {
        const u64 value = lo & ((u64{1} << n) - 1);
        lo = (lo >> n) | (hi << (64 - n));
        hi >>= n;
        return value;
    }
    void Skip(u32 n) {
        lo = (lo >> n) | (hi << (64 - n));
        hi >>= n;
    }
    void Keep(u32 n) {
        if (n < 64) {
            lo &= (u64{1} << n) - 1;
            hi = 0;
        } else if (n < 128) {
            hi &= (u64{1} << (n - 64)) - 1;
        }
    }
};

// Reads whole groups, so out needs room for four values past count.
static void DecodeValues(Bits128 bits, IntegerEncoding encoding, u32 num_bits, u32 count,
                         const u8* values, u8* out) {
    const u32 mask = (1U << num_bits) - 1;
    switch (encoding) {
    case IntegerEncoding::JustBits:
        for (u32 i = 0; i < count; ++i) {
            out[i] = values[bits.Take(num_bits)];
        }
        break;
    case IntegerEncoding::Trit:
        for (u32 i = 0; i < count; i += 5) {
            const u64 v = bits.Take(num_bits * 5 + 8);
            const u32 n = num_bits;
            const u32 T = static_cast<u32>(
                ((v >> n) & 3) | (((v >> (2 * n + 2)) & 3) << 2) | (((v >> (3 * n + 4)) & 1) << 4) |
                (((v >> (4 * n + 5)) & 3) << 5) | (((v >> (5 * n + 7)) & 1) << 7));
            const u32 t = TRITS[T];
            out[i] = values[((t & 3) << n) | (v & mask)];
            out[i + 1] = values[(((t >> 2) & 3) << n) | ((v >> (n + 2)) & mask)];
            out[i + 2] = values[(((t >> 4) & 3) << n) | ((v >> (2 * n + 4)) & mask)];
            out[i + 3] = values[(((t >> 6) & 3) << n) | ((v >> (3 * n + 5)) & mask)];
            out[i + 4] = values[((t >> 8) << n) | ((v >> (4 * n + 7)) & mask)];
        }
        break;
    case IntegerEncoding::Quint:
        for (u32 i = 0; i < count; i += 3) {
            const u64 v = bits.Take(num_bits * 3 + 7);
            const u32 n = num_bits;
            const u32 Q = static_cast<u32>(((v >> n) & 7) | (((v >> (2 * n + 3)) & 3) << 3) |
                                           (((v >> (3 * n + 5)) & 3) << 5));
            const u32 q = QUINTS[Q];
            out[i] = values[((q & 7) << n) | (v & mask)];
            out[i + 1] = values[(((q >> 3) & 7) << n) | ((v >> (n + 3)) & mask)];
            out[i + 2] = values[((q >> 6) << n) | ((v >> (2 * n + 5)) & mask)];
        }
        break;
    }
}

static __m128i ReverseBits(__m128i v) {
    const __m128i nibble = _mm_set1_epi8(0xF);
    const __m128i low = _mm_setr_epi8(0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15);
    const __m128i high = _mm_slli_epi16(low, 4);
    v = _mm_shuffle_epi8(v, _mm_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0));
    return _mm_or_si128(_mm_shuffle_epi8(high, _mm_and_si128(v, nibble)),
                        _mm_shuffle_epi8(low, _mm_and_si128(_mm_srli_epi16(v, 4), nibble)));
}

// Bilinear weight infill, C.2.18. Rows are written 16 bytes at a time.
static void Infill(const u8* grid, u32 grid_width, u32 grid_height, u32 bw, u32 bh, u8* out) {
    const Axis& xs = AXES[bw][grid_width];
    const Axis& ys = AXES[bh][grid_height];
    const __m128i left = _mm_load_si128(reinterpret_cast<const __m128i*>(xs.index.data()));
    const __m128i right = _mm_add_epi8(left, _mm_set1_epi8(1));
    const __m128i fs = _mm_load_si128(reinterpret_cast<const __m128i*>(xs.fraction.data()));
    const __m128i round = _mm_set1_epi16(8);
    for (u32 t = 0; t < bh; ++t) {
        const u8* row = grid + ys.index[t] * grid_width;
        const __m128i g0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row));
        const __m128i g1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + grid_width));
        const __m128i ft = _mm_set1_epi8(static_cast<char>(ys.fraction[t]));
        // w11 = (fs * ft + 8) >> 4 is at most 14; the four weights add up to 16.
        const __m128i zero = _mm_setzero_si128();
        const auto product = [&](__m128i f) {
            return _mm_srli_epi16(
                _mm_add_epi16(_mm_maddubs_epi16(f, _mm_unpacklo_epi8(ft, zero)), round), 4);
        };
        const __m128i w11 = _mm_packus_epi16(product(_mm_unpacklo_epi8(fs, zero)),
                                             product(_mm_unpackhi_epi8(fs, zero)));
        const __m128i w10 = _mm_sub_epi8(ft, w11);
        const __m128i w01 = _mm_sub_epi8(fs, w11);
        const __m128i w00 = _mm_sub_epi8(_mm_sub_epi8(_mm_set1_epi8(16), fs), w10);
        const __m128i p00 = _mm_shuffle_epi8(g0, left), p01 = _mm_shuffle_epi8(g0, right);
        const __m128i p10 = _mm_shuffle_epi8(g1, left), p11 = _mm_shuffle_epi8(g1, right);
        const __m128i lo = _mm_add_epi16(
            _mm_maddubs_epi16(_mm_unpacklo_epi8(p00, p01), _mm_unpacklo_epi8(w00, w01)),
            _mm_maddubs_epi16(_mm_unpacklo_epi8(p10, p11), _mm_unpacklo_epi8(w10, w11)));
        const __m128i hi = _mm_add_epi16(
            _mm_maddubs_epi16(_mm_unpackhi_epi8(p00, p01), _mm_unpackhi_epi8(w00, w01)),
            _mm_maddubs_epi16(_mm_unpackhi_epi8(p10, p11), _mm_unpackhi_epi8(w10, w11)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + t * bw),
                         _mm_packus_epi16(_mm_srli_epi16(_mm_add_epi16(lo, round), 4),
                                          _mm_srli_epi16(_mm_add_epi16(hi, round), 4)));
    }
}

// SelectPartition for a whole block. Only the low six bits of each sum matter.
static void Partitions(u32 seed, u32 count, u32 bw, u32 bh, u8* out) {
    const u32 scale = bw * bh < 32 ? 2 : 1;
    const u32 rnum = hash52(seed + (count - 1) * 1024);
    const auto square = [rnum](u32 shift) {
        const u32 v = (rnum >> shift) & 0xF;
        return v * v;
    };
    u32 sh1 = (seed & 2) ? 4 : 5;
    u32 sh2 = count == 3 ? 6 : 5;
    if (!(seed & 1)) {
        std::swap(sh1, sh2);
    }
    const __m128i x0 = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
    const __m128i x1 = _mm_setr_epi16(8, 9, 10, 11, 12, 13, 14, 15);
    const __m128i low = _mm_set1_epi16(0xFF);
    const __m128i six = _mm_set1_epi8(0x3F);
    __m128i sums[4];
    __m128i steps[4];
    for (u32 i = 0; i < 4; ++i) {
        const __m128i dx = _mm_set1_epi16(static_cast<s16>((square(i * 8) >> sh1) * scale));
        const u32 dy = (square(i * 8 + 4) >> sh2) * scale;
        const __m128i x = _mm_packus_epi16(_mm_and_si128(_mm_mullo_epi16(x0, dx), low),
                                           _mm_and_si128(_mm_mullo_epi16(x1, dx), low));
        // Offsets are rnum >> 14, 10, 6 and 2.
        sums[i] = _mm_add_epi8(x, _mm_set1_epi8(static_cast<char>(rnum >> (14 - 4 * i))));
        steps[i] = _mm_set1_epi8(static_cast<char>(dy));
    }
    const __m128i use2 = _mm_set1_epi8(count >= 3 ? 0x3F : 0);
    const __m128i use3 = _mm_set1_epi8(count >= 4 ? 0x3F : 0);
    for (u32 y = 0; y < bh; ++y) {
        const __m128i a = _mm_and_si128(sums[0], six);
        const __m128i b = _mm_and_si128(sums[1], six);
        const __m128i c = _mm_and_si128(sums[2], use2);
        const __m128i d = _mm_and_si128(sums[3], use3);
        const __m128i cd = _mm_max_epu8(c, d);
        const __m128i bcd = _mm_max_epu8(b, cd);
        const __m128i not0 = _mm_cmpgt_epi8(bcd, a);
        const __m128i not1 = _mm_cmpgt_epi8(cd, b);
        const __m128i not2 = _mm_cmpgt_epi8(d, c);
        // 0, 1, 2 or 3: each mask that holds after the previous ones adds one.
        const __m128i m1 = _mm_and_si128(not0, not1);
        const __m128i m2 = _mm_and_si128(m1, not2);
        const __m128i index =
            _mm_sub_epi8(_mm_setzero_si128(), _mm_add_epi8(not0, _mm_add_epi8(m1, m2)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + y * bw), index);
        for (u32 i = 0; i < 4; ++i) {
            sums[i] = _mm_add_epi8(sums[i], steps[i]);
        }
    }
}

static bool Decode(std::span<const u8, 16> in, u32 bw, u32 bh, std::span<u32, 12 * 12> out) {
    Bits128 block;
    std::memcpy(&block, in.data(), sizeof(block));
    const u32 low = static_cast<u32>(block.lo);
    const Mode& mode = MODES[low & 0x7FF];
    if (mode.weight_bits == 0 || mode.width > bw || mode.height > bh) {
        return false;
    }
    const u32 parts = ((low >> 11) & 3) + 1;
    if (parts == 4 && mode.dual) {
        return false;
    }

    // Endpoint modes. Bits between the endpoint values and the weights hold the plane
    // selector, then the rest of the endpoint modes.
    constexpr u32 HdrModes =
        (1U << 2) | (1U << 3) | (1U << 7) | (1U << 11) | (1U << 14) | (1U << 15);
    u32 endpoint_modes[4];
    u32 start = 17;
    u32 count = 0;
    s32 color_bits = 128 - mode.weight_bits - (mode.dual ? 2 : 0);
    if (parts == 1) {
        const u32 cem = (low >> 13) & 0xF;
        endpoint_modes[0] = cem;
        if ((HdrModes >> cem) & 1) {
            return false;
        }
        count = ((cem >> 2) + 1) * 2;
    } else {
        start = 29;
        const u32 base_cem = (low >> 23) & 0x3F;
        const u32 base = base_cem & 3;
        u32 cem = base_cem >> 2;
        if (base != 0) {
            const u32 extra_bits = parts * 3 - 4;
            const u32 offset = 128 - mode.weight_bits - extra_bits;
            color_bits -= extra_bits;
            Bits128 tail = block;
            if (offset >= 64) {
                tail = {block.hi, 0};
            }
            if (offset & 63) {
                tail.Skip(offset & 63);
            }
            cem |= static_cast<u32>(tail.lo & ((1U << extra_bits) - 1)) << 4;
        }
        for (u32 i = 0; i < parts; ++i) {
            const u32 m =
                base == 0 ? cem
                          : ((base - 1 + ((cem >> i) & 1)) << 2) | ((cem >> (parts + 2 * i)) & 3);
            endpoint_modes[i] = m;
            if ((HdrModes >> m) & 1) {
                return false;
            }
            count += ((m >> 2) + 1) * 2;
        }
    }
    color_bits -= start;
    if (count > MaxColorValues || color_bits < static_cast<s32>((13 * count + 4) / 5)) {
        return false;
    }

    std::array<u8, MaxColorValues + 4> colors;
    {
        Bits128 bits = block;
        bits.Skip(start);
        bits.Keep(static_cast<u32>(color_bits));
        const u32 id = COLOR_ENCODINGS[count][color_bits];
        DecodeValues(bits, static_cast<IntegerEncoding>(id / 9), id % 9, count,
                     COLOR_VALUES[id].data(), colors.data());
    }
    // R0 R1 G0 G1 B0 B1 A0 A1
    alignas(16) u8 endpoints[4][8];
    std::array<u32, 8> wide;
    const u8* next = colors.data();
    for (u32 i = 0; i < parts; ++i) {
        const u32 n = ((endpoint_modes[i] >> 2) + 1) * 2;
        for (u32 j = 0; j < n; ++j) {
            wide[j] = next[j];
        }
        next += n;
        const u32* values = wide.data();
        Pixel e0, e1;
        ComputeEndpoints(e0, e1, values, endpoint_modes[i]);
        for (u32 c = 0; c < 4; ++c) {
            // Pixel keeps A, R, G, B.
            endpoints[i][c * 2] = static_cast<u8>(e0.Component((c + 1) & 3));
            endpoints[i][c * 2 + 1] = static_cast<u8>(e1.Component((c + 1) & 3));
        }
    }

    // Weights are stored from the top bit down. Both stores below may run past a row or grid.
    // Zero the unused lanes when the last group has fewer than four texels.
    alignas(16) u8 weights[2][144 + 16]{};
    {
        Bits128 bits;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&bits),
                         ReverseBits(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in.data()))));
        bits.Keep(mode.weight_bits);
        const IntegerEncodedValue encoding = ASTC_ENCODINGS_VALUES[mode.max_weight];
        const bool full = mode.width == bw && mode.height == bh;
        // Infill reads up to one row and 16 bytes past the last row, with zero weight.
        alignas(16) u8 grid[2][64 + 32]{};
        u8* const first = full && !mode.dual ? weights[0] : grid[0];
        DecodeValues(bits, encoding.encoding, encoding.num_bits, mode.count,
                     WEIGHT_VALUES[mode.max_weight].data(), first);
        if (mode.dual) {
            const __m128i even = _mm_set1_epi16(0xFF);
            for (u32 i = 0; i < mode.count; i += 32) {
                const __m128i a = _mm_load_si128(reinterpret_cast<const __m128i*>(grid[0] + i));
                const __m128i b =
                    _mm_load_si128(reinterpret_cast<const __m128i*>(grid[0] + i + 16));
                _mm_store_si128(reinterpret_cast<__m128i*>(grid[0] + i / 2),
                                _mm_packus_epi16(_mm_and_si128(a, even), _mm_and_si128(b, even)));
                _mm_store_si128(reinterpret_cast<__m128i*>(grid[1] + i / 2),
                                _mm_packus_epi16(_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8)));
            }
        }
        for (u32 plane = 0; plane < (mode.dual ? 2U : 1U); ++plane) {
            if (!full) {
                Infill(grid[plane], mode.width, mode.height, bw, bh, weights[plane]);
            } else if (mode.dual) {
                std::memcpy(weights[plane], grid[plane], 32);
            }
        }
    }

    u8 partition[144 + 16];
    if (parts > 1) {
        Partitions((low >> 13) & 0x3FF, parts, bw, bh, partition);
    }
    __m128i second_plane = _mm_setzero_si128();
    if (mode.dual) {
        const u32 offset = start + static_cast<u32>(color_bits);
        const u32 channel = ((in[offset / 8] | (u32{in[offset / 8 + 1]} << 8)) >> (offset % 8)) & 3;
        second_plane = _mm_set1_epi64x(static_cast<s64>(u64{0xFFFF} << (channel * 16)));
    }

    // With 8-bit endpoints and S = e0 * (64 - w) + e1 * w, DecompressBlock's 16-bit
    // interpolation and rounding equal (S + 32 - (S >> 13)) >> 6 for every S up to 255 * 64.
    const u32 texels = bw * bh;
    const __m128i sixty_four = _mm_set1_epi8(64);
    const auto interpolate = [](__m128i ends, __m128i w) {
        const __m128i s = _mm_maddubs_epi16(ends, w);
        return _mm_srli_epi16(
            _mm_add_epi16(_mm_sub_epi16(s, _mm_srli_epi16(s, 13)), _mm_set1_epi16(32)), 6);
    };
    const __m128i pair0 = _mm_setr_epi8(0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 2, 3, 2, 3, 2, 3);
    const __m128i pair1 = _mm_add_epi8(pair0, _mm_set1_epi8(4));
    __m128i ends0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(endpoints[0]));
    ends0 = _mm_unpacklo_epi64(ends0, ends0);
    __m128i ends1 = ends0;
    const auto weight_pairs = [&](const u8* w) {
        s32 four;
        std::memcpy(&four, w, sizeof(four));
        const __m128i v = _mm_cvtsi32_si128(four);
        return _mm_unpacklo_epi8(_mm_sub_epi8(sixty_four, v), v);
    };
    for (u32 i = 0; i < texels; i += 4) {
        const __m128i w = weight_pairs(weights[0] + i);
        __m128i w0 = _mm_shuffle_epi8(w, pair0);
        __m128i w1 = _mm_shuffle_epi8(w, pair1);
        if (mode.dual) {
            const __m128i v = weight_pairs(weights[1] + i);
            w0 = _mm_blendv_epi8(w0, _mm_shuffle_epi8(v, pair0), second_plane);
            w1 = _mm_blendv_epi8(w1, _mm_shuffle_epi8(v, pair1), second_plane);
        }
        if (parts > 1) {
            const auto load = [&](u32 a, u32 b) {
                return _mm_unpacklo_epi64(
                    _mm_loadl_epi64(reinterpret_cast<const __m128i*>(endpoints[partition[a]])),
                    _mm_loadl_epi64(reinterpret_cast<const __m128i*>(endpoints[partition[b]])));
            };
            // The last group of a 5-wide block may run past it: rows leave valid indices there.
            ends0 = load(i, i + 1);
            ends1 = load(i + 2, i + 3);
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + i),
                         _mm_packus_epi16(interpolate(ends0, w0), interpolate(ends1, w1)));
    }
    return true;
}

} // namespace FastLDR
#endif

// Void extent blocks hold one color. The reserved and HDR forms decode to zero, as in FillError.
static bool SolidBlock(std::span<const u8, 16> in, u32& color) {
    const u32 mode = in[0] | u32{in[1]} << 8;
    if ((mode & 0x1FF) != 0x1FC) {
        return false;
    }
    const bool ldr = (mode & 0xE00) == 0xC00;
    color = ldr ? in[9] | u32{in[11]} << 8 | u32{in[13]} << 16 | u32{in[15]} << 24 : 0;
    return true;
}

// The same bytes as DecompressBlock.
static void DecompressBlockFast(std::span<const u8, 16> in, u32 bw, u32 bh,
                                std::span<u32, 12 * 12> out) {
    if (u32 color; SolidBlock(in, color)) {
        std::fill_n(out.data(), size_t{bw} * bh, color);
        return;
    }
#ifdef ASTC_SSE41
    if (Common::g_cpu_caps.sse4_1 && FastLDR::Decode(in, bw, bh, out)) {
        return;
    }
#endif
    DecompressBlock(in, bw, bh, out);
}
void Decompress(std::span<const uint8_t> data, uint32_t width, uint32_t height, uint32_t depth,
                uint32_t block_width, uint32_t block_height, std::span<uint8_t> output) {
    const u32 rows = Common::DivideUp(height, block_height);
    const u32 cols = Common::DivideUp(width, block_width);

    Common::ThreadWorker& workers{GetThreadWorkers()};

    for (u32 z = 0; z < depth; ++z) {
        // Also when queueing a row throws: the rows already queued use the caller's buffers.
        SCOPE_EXIT {
            workers.WaitForRequests();
        };
        const u32 depth_offset = z * height * width * 4;
        for (u32 y_index = 0; y_index < rows; ++y_index) {
            auto decompress_stride = [data, width, height, block_width, block_height, output, rows,
                                      cols, z, depth_offset, y_index] {
                const u32 y = y_index * block_height;
                for (u32 x_index = 0; x_index < cols; ++x_index) {
                    const u32 block_index = (z * rows * cols) + (y_index * cols) + x_index;
                    const u32 x = x_index * block_width;

                    const std::span<const u8, 16> blockPtr{data.subspan(block_index * 16, 16)};

                    // Blocks can be at most 12x12
                    std::array<u32, 12 * 12> uncompData;
                    DecompressBlockFast(blockPtr, block_width, block_height, uncompData);

                    u32 decompWidth = (std::min)(block_width, width - x);
                    u32 decompHeight = (std::min)(block_height, height - y);

                    const std::span<u8> outRow = output.subspan(depth_offset + (y * width + x) * 4);
                    for (u32 h = 0; h < decompHeight; ++h) {
                        std::memcpy(outRow.data() + h * width * 4,
                                    uncompData.data() + h * block_width, decompWidth * 4);
                    }
                }
            };
            workers.QueueWork(std::move(decompress_stride));
        }
    }
}

// What IsOpaque needs from a block's 11 mode bits, which are all DecodeBlockInfo reads (a void
// extent block also needs bits 10 and 11 set, checked per block).
struct BlockModeInfo {
    bool error;
    bool void_extent;
    bool void_extent_hdr;
    bool dual_plane;
    u16 weight_bits;
};

static std::array<BlockModeInfo, 2048> MakeBlockModeInfos() {
    std::array<BlockModeInfo, 2048> infos{};
    for (u32 mode = 0; mode < infos.size(); ++mode) {
        // Bit 11 set, so a void extent mode decodes without its reserved-bit error.
        const std::array<u8, 16> block{static_cast<u8>(mode), static_cast<u8>((mode >> 8) | 0x8)};
        InputBitStream strm(block);
        const TexelWeightParams params = DecodeBlockInfo(strm);
        BlockModeInfo& info = infos[mode];
        info.void_extent = params.m_bVoidExtentLDR || params.m_bVoidExtentHDR;
        info.void_extent_hdr = params.m_bVoidExtentHDR;
        info.error = params.m_bError && !info.void_extent;
        info.dual_plane = params.m_bDualPlane;
        info.weight_bits = info.error || info.void_extent
                               ? u16{0}
                               : static_cast<u16>(params.GetPackedBitSize());
    }
    return infos;
}

static bool IsOpaqueRange(std::span<const uint8_t> data,
                          const std::array<BlockModeInfo, 2048>& mode_infos,
                          const std::atomic<bool>* stop) {
    // Endpoint modes with an alpha channel: LDR luminance+alpha (4, 5), RGB scale + two alpha
    // (10), LDR RGBA (12, 13) and HDR RGBA (14, 15).
    constexpr u32 AlphaModes = (1U << 4) | (1U << 5) | (1U << 10) | (1U << 12) | (1U << 13) |
                               (1U << 14) | (1U << 15);
    for (size_t offset = 0; offset + 16 <= data.size(); offset += 16) {
        if (stop != nullptr && (offset & 1023) == 0 && stop->load(std::memory_order_relaxed)) {
            return false;
        }
        const std::span<const u8> block = data.subspan(offset, 16);
        u32 low;
        std::memcpy(&low, block.data(), sizeof(low));
        const BlockModeInfo& info = mode_infos[low & 0x7FF];
        if (info.error) {
            continue; // decodes to the opaque error colour
        }
        if (info.void_extent) {
            if ((low & 0xC00) != 0xC00) {
                continue; // reserved bits clear: the error colour too
            }
            // One RGBA16 colour in bits 64-127: UNORM16, or FP16 for HDR.
            const u32 alpha = block[14] | (u32{block[15]} << 8);
            if (alpha != (info.void_extent_hdr ? 0x3C00U : 0xFFFFU)) {
                return false;
            }
            continue;
        }
        const u32 partitions = ((low >> 11) & 3) + 1;
        if (partitions == 4 && info.dual_plane) {
            continue;
        }
        if (partitions == 1) {
            if ((AlphaModes >> ((low >> 13) & 0xF)) & 1) {
                return false;
            }
            continue;
        }
        // Bits 13-22 are the partition index.
        const u32 base_cem = (low >> 23) & 0x3F;
        const u32 base_mode = base_cem & 3;
        if (base_mode == 0) {
            if ((AlphaModes >> (base_cem >> 2)) & 1) {
                return false;
            }
            continue;
        }
        // The rest of the per-partition modes sit just below the weights (DecompressBlock).
        const u32 weight_bits = info.weight_bits;
        if (weight_bits < 24 || weight_bits > 96) {
            continue;
        }
        const u32 extra_bits = partitions == 2 ? 2 : partitions == 3 ? 5 : 8;
        const u32 extra_offset = 128 - weight_bits - extra_bits;
        u32 extra = 0;
        for (u32 bit = 0; bit < extra_bits; ++bit) {
            const u32 position = extra_offset + bit;
            extra |= ((block[position / 8] >> (position % 8)) & 1U) << bit;
        }
        u32 cem = ((extra << 6) | base_cem) >> 2;
        const u32 classes = cem;
        cem >>= partitions;
        for (u32 i = 0; i < partitions; ++i) {
            const u32 mode = ((base_mode - (((classes >> i) & 1) != 0 ? 0 : 1)) << 2) |
                             ((cem >> (2 * i)) & 3);
            if ((AlphaModes >> mode) & 1) {
                return false;
            }
        }
    }
    return true;
}

bool IsOpaque(std::span<const std::span<const uint8_t>> spans) {
    // Decoding each block's mode bit by bit took ~12% of title 1's long frames, where every
    // new ASTC texture is scanned (its title screen streams them in by the thousand).
    static const std::array<BlockModeInfo, 2048> mode_infos = MakeBlockModeInfos();
    constexpr size_t ParallelMinBytes = 128 * 1024;
    constexpr size_t ChunkBytes = 64 * 1024;

    size_t total_bytes = 0;
    for (const auto& s : spans) {
        total_bytes += s.size() & ~size_t{15};
    }
    if (total_bytes < 16) {
        return true;
    }
    if (total_bytes < ParallelMinBytes) {
        for (const auto& s : spans) {
            if (!IsOpaqueRange(s, mode_infos, nullptr)) {
                return false;
            }
        }
        return true;
    }

    // Quick probe before waking worker threads or faulting every page of a large image:
    // check the first up to 16 blocks plus 7 evenly-spaced blocks across the mapped spans.
    // Non-opaque textures (BC3) bail out in microseconds instead of scanning tens of MiB.
    for (const auto& s : spans) {
        const size_t aligned = s.size() & ~size_t{15};
        if (aligned != 0) {
            if (!IsOpaqueRange(s.first((std::min)(aligned, size_t{256})), mode_infos, nullptr)) {
                return false;
            }
            break;
        }
    }
    const size_t total_blocks = total_bytes / 16;
    constexpr size_t NumProbes = 8;
    for (size_t probe = 1; probe < NumProbes; ++probe) {
        const size_t target_byte = ((probe * total_blocks) / NumProbes) * 16;
        size_t acc = 0;
        for (const auto& s : spans) {
            const size_t aligned = s.size() & ~size_t{15};
            if (target_byte < acc + aligned) {
                const size_t off = target_byte - acc;
                if (!IsOpaqueRange(s.subspan(off, 16), mode_infos, nullptr)) {
                    return false;
                }
                break;
            }
            acc += aligned;
        }
    }

    std::vector<std::span<const uint8_t>> chunks;
    chunks.reserve(total_bytes / ChunkBytes + spans.size() + 1);
    for (const auto& s : spans) {
        const size_t aligned = s.size() & ~size_t{15};
        for (size_t off = 0; off < aligned; off += ChunkBytes) {
            chunks.push_back(s.subspan(off, (std::min)(ChunkBytes, aligned - off)));
        }
    }
    if (chunks.size() <= 1) {
        return chunks.empty() || IsOpaqueRange(chunks[0], mode_infos, nullptr);
    }

    std::atomic<size_t> next_chunk{0};
    std::atomic<bool> found_alpha{false};
    const auto scan = [&] {
        for (;;) {
            if (found_alpha.load(std::memory_order_relaxed)) {
                return;
            }
            const size_t idx = next_chunk.fetch_add(1, std::memory_order_relaxed);
            if (idx >= chunks.size()) {
                return;
            }
            if (!IsOpaqueRange(chunks[idx], mode_infos, &found_alpha)) {
                found_alpha.store(true, std::memory_order_relaxed);
                return;
            }
        }
    };
    constexpr size_t MaxHelpers = 7;
    std::latch helpers{static_cast<std::ptrdiff_t>(MaxHelpers)};
    size_t queued = 0;
    auto& workers = GetThreadWorkers();
    while (queued < MaxHelpers && queued + 1 < chunks.size() &&
           workers.TryQueueWork([&] {
               scan();
               helpers.count_down();
           })) {
        ++queued;
    }
    helpers.count_down(static_cast<std::ptrdiff_t>(MaxHelpers - queued));
    scan();
    helpers.wait();
    return !found_alpha.load(std::memory_order_relaxed);
}

bool IsOpaque(std::span<const uint8_t> data) {
    return IsOpaque(std::span<const std::span<const uint8_t>>{&data, 1});
}

} // namespace Tegra::Texture::ASTC
