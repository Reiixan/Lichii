// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <string_view>
#include <map>
#include <span>
#include <vector>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "common/common_types.h"
#include "shader_recompiler/frontend/ir/program.h"


namespace Shader::Backend::SPIRV {
namespace {

constexpr u32 GUEST_WARP_LANES = 32;
constexpr u32 LayoutRowMajor = 0;
constexpr u32 LayoutColumnMajor = 1;

// A cooperative matrix needs its whole subgroup: every row of the workgroup fills whole warps and
// the pipeline is created with full subgroups. Cooperative matrices also need the Vulkan memory
// model, which has no Coherent decoration, so a program that needs coherent memory keeps the
// emulation.
bool SupportsCooperativeHmma(const IR::Program& program) {
    return program.stage == Stage::Compute && program.workgroup_size[0] != 0 &&
           program.workgroup_size[0] % GUEST_WARP_LANES == 0 &&
           !program.info.requires_coherent_global_memory &&
           !program.info.requires_coherent_image_memory;
}

// Sirit lacks the cooperative matrix instructions. They are emitted as instructions with the same
// word layout, and PatchCooperativeHmma replaces the opcodes after assembly: OpTypeStruct for the
// types, OpSelect for the multiply-add, an OpLoad of a matrix for a load and a 7-word OpStore of a
// multiply-add result for a store. The type operands are constants that no real structure has as
// members.
void DeclareCooperativeMatrices(Sirit::Module& module, u32 spirv_version) {
    module.AddExtension("SPV_KHR_cooperative_matrix");
    module.AddCapability(spv::Capability::CooperativeMatrixKHR);
    module.AddCapability(spv::Capability::Float16);
    if (spirv_version < 0x00010500) {
        module.AddExtension("SPV_KHR_vulkan_memory_model");
    }
    module.AddCapability(spv::Capability::VulkanMemoryModel);
    module.AddCapability(spv::Capability::VulkanMemoryModelDeviceScope);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::Vulkan);
}

Id DefineMatrixType(Sirit::Module& module, Id u32_type, Id component, u32 rows, u32 cols,
                    spv::CooperativeMatrixUse use) {
    const auto constant{[&](u32 value) { return module.Constant(u32_type, value); }};
    return module.TypeStruct(component, constant(static_cast<u32>(spv::Scope::Subgroup)),
                             constant(rows), constant(cols), constant(static_cast<u32>(use)));
}

// fp16 matrices: A is the given rows by 16, B 16 by the given columns and the accumulator rows by
// columns.
CooperativeHmmaTypes DefineCooperativeHmmaTypes(Sirit::Module& module, Id u32_type, u32 rows,
                                                u32 columns, u32 spirv_version) {
    DeclareCooperativeMatrices(module, spirv_version);
    const Id float16{module.TypeFloat(16)};
    const auto matrix{[&](u32 matrix_rows, u32 matrix_columns, spv::CooperativeMatrixUse use) {
        return DefineMatrixType(module, u32_type, float16, matrix_rows, matrix_columns, use);
    }};
    const Id matrix_c{matrix(rows, columns, spv::CooperativeMatrixUse::MatrixAccumulatorKHR)};
    return CooperativeHmmaTypes{
        .float16 = float16,
        .float16x2 = module.TypeVector(float16, 2),
        .matrix_a = matrix(rows, 16, spv::CooperativeMatrixUse::MatrixAKHR),
        .matrix_b = matrix(16, columns, spv::CooperativeMatrixUse::MatrixBKHR),
        .matrix_c = matrix_c,
        .product = matrix_c,
        .rows = rows,
    };
}

// 8x8 tiles for hosts whose only shape is 8x8x8 (Apple GPUs' simdgroup matrices through
// MoltenVK): fp16 A, B and C/D tiles, and an fp32 accumulator for the multiply-add.
CooperativeHmmaTypes DefineCooperativeHmmaTileTypes(Sirit::Module& module, Id u32_type,
                                                    u32 spirv_version) {
    DeclareCooperativeMatrices(module, spirv_version);
    const Id float16{module.TypeFloat(16)};
    const Id float32{module.TypeFloat(32)};
    const Id matrix_f32{DefineMatrixType(module, u32_type, float32, 8, 8,
                                         spv::CooperativeMatrixUse::MatrixAccumulatorKHR)};
    return CooperativeHmmaTypes{
        .float16 = float16,
        .float16x2 = module.TypeVector(float16, 2),
        .matrix_a =
            DefineMatrixType(module, u32_type, float16, 8, 8, spv::CooperativeMatrixUse::MatrixAKHR),
        .matrix_b =
            DefineMatrixType(module, u32_type, float16, 8, 8, spv::CooperativeMatrixUse::MatrixBKHR),
        .matrix_c = DefineMatrixType(module, u32_type, float16, 8, 8,
                                     spv::CooperativeMatrixUse::MatrixAccumulatorKHR),
        .matrix_f32 = matrix_f32,
        .product = matrix_f32,
    };
}

// HMMA.16816.F16 on a cooperative matrix. Each lane already holds its share of the matrices in
// registers, so no data moves between lanes or through memory: the lane's halves become the
// matrix's local elements. Vulkan leaves their order to the driver; NVIDIA's is the guest's except
// that A's middle registers swap (see the self-test in vk_cooperative_hmma_test.cpp).
Id EmitCooperativeHmma(Sirit::Module& module, const CooperativeHmmaTypes& types, Id u32_type,
                       Id u32x2_type, Id a, Id b, Id c, u32 depth = 16) {
    const auto insert_word{[&](Id matrix_type, Id matrix, Id vector, u32 word, u32 slot) {
        const Id halves{module.OpBitcast(types.float16x2,
                                         module.OpCompositeExtract(u32_type, vector, word))};
        for (u32 half = 0; half < 2; ++half) {
            matrix = module.OpCompositeInsert(
                matrix_type, module.OpCompositeExtract(types.float16, halves, half), matrix,
                slot * 2 + half);
        }
        return matrix;
    }};
    const auto insert_zero_word{[&](Id matrix_type, Id matrix, u32 slot) {
        const Id zero_half{module.OpBitcast(types.float16x2, module.Constant(u32_type, 0U))};
        for (u32 half = 0; half < 2; ++half) {
            matrix = module.OpCompositeInsert(
                matrix_type, module.OpCompositeExtract(types.float16, zero_half, half), matrix,
                slot * 2 + half);
        }
        return matrix;
    }};
    constexpr std::array<u32, 4> a_words{0, 2, 1, 3};
    Id matrix_a{module.OpUndef(types.matrix_a)};
    for (u32 slot = 0; slot < a_words.size(); ++slot) {
        if (depth == 8 && a_words[slot] >= 2) {
            matrix_a = insert_zero_word(types.matrix_a, matrix_a, slot);
        } else {
            matrix_a = insert_word(types.matrix_a, matrix_a, a, a_words[slot], slot);
        }
    }
    Id matrix_b{module.OpUndef(types.matrix_b)};
    Id matrix_c{module.OpUndef(types.matrix_c)};
    for (u32 slot = 0; slot < 2; ++slot) {
        if (depth == 8 && slot >= 1) {
            matrix_b = insert_zero_word(types.matrix_b, matrix_b, slot);
        } else {
            matrix_b = insert_word(types.matrix_b, matrix_b, b, slot, slot);
        }
        matrix_c = insert_word(types.matrix_c, matrix_c, c, slot, slot);
    }
    // OpCooperativeMatrixMulAddKHR after PatchCooperativeHmma.
    const Id matrix_d{module.OpSelect(types.matrix_c, matrix_a, matrix_b, matrix_c)};
    const auto extract_word{[&](u32 word) {
        return module.OpBitcast(
            u32_type,
            module.OpCompositeConstruct(
                types.float16x2, module.OpCompositeExtract(types.float16, matrix_d, word * 2),
                module.OpCompositeExtract(types.float16, matrix_d, word * 2 + 1)));
    }};
    return module.OpCompositeConstruct(u32x2_type, extract_word(0), extract_word(1));
}

Id SharedWord(EmitContext& ctx, Id index) {
    if (ctx.uses_explicit_workgroup_layout) {
        return ctx.OpAccessChain(ctx.shared_u32, ctx.shared_memory_u32, ctx.u32_zero_value, index);
    }
    return ctx.OpAccessChain(ctx.shared_u32, ctx.shared_memory_u32, index);
}

void SubgroupBarrier(EmitContext& ctx) {
    const Id scope{ctx.Const(static_cast<u32>(spv::Scope::Subgroup))};
    ctx.OpControlBarrier(scope, scope,
                         ctx.BarrierSemantics(spv::MemorySemanticsMask::AcquireRelease |
                                              spv::MemorySemanticsMask::WorkgroupMemory));
}

// The instruction a value names, through copies (Identity), when each copy on the way has no other
// user: a register copy (MOV) that also feeds a store keeps its value needed elsewhere.
const IR::Inst* ExclusiveSource(const IR::Value& value) {
    IR::Value current{value};
    while (current.IsIdentity()) {
        const IR::Inst* const copy{current.Inst()};
        if (copy->UseCount() != 1) {
            return nullptr;
        }
        current = copy->Arg(0);
    }
    return current.IsImmediate() ? nullptr : current.Inst();
}

// The multiply-add whose D an HMMA takes as its C, when the C words are exactly that D's (in
// order) and nothing else reads them: C = (D.0, D.1) of a TensorMulAdd that has no other uses.
const IR::Inst* ChainedAccumulatorSource(const IR::Inst& inst) {
    const IR::Value c{inst.Arg(2)};
    if (c.IsImmediate()) {
        return nullptr;
    }
    const IR::Inst* const construct{c.InstRecursive()};
    if (construct->GetOpcode() != IR::Opcode::CompositeConstructU32x2 ||
        construct->UseCount() != 1) {
        return nullptr;
    }
    const IR::Inst* source{};
    for (u32 word = 0; word < 2; ++word) {
        const IR::Value element{construct->Arg(word)};
        if (element.IsImmediate()) {
            return nullptr;
        }
        const IR::Inst* const extract{ExclusiveSource(element)};
        if (!extract || extract->GetOpcode() != IR::Opcode::CompositeExtractU32x2 ||
            extract->UseCount() != 1 || !extract->Arg(1).IsImmediate() ||
            extract->Arg(1).U32() != word || extract->Arg(0).IsImmediate()) {
            return nullptr;
        }
        const IR::Inst* const result{extract->Arg(0).InstRecursive()};
        if (result->GetOpcode() != IR::Opcode::TensorMulAdd || (source && source != result)) {
            return nullptr;
        }
        source = result;
    }
    // Its two extracts are its only uses.
    return source->UseCount() == 2 ? source : nullptr;
}

// Whether an HMMA's C is all zeros (a fresh accumulator).
bool HasZeroAccumulator(const IR::Inst& inst) {
    const IR::Value c{inst.Arg(2)};
    if (c.IsImmediate()) {
        return false;
    }
    const IR::Inst* const construct{c.InstRecursive()};
    if (construct->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
        return false;
    }
    for (u32 word = 0; word < 2; ++word) {
        const IR::Value element{construct->Arg(word)};
        if (!element.IsImmediate() || element.U32() != 0) {
            return false;
        }
    }
    return true;
}

// Words between rows (columns of B) of a 16x16 fp16 scratch tile. 8 would be dense, but rows 8 apart
// then share LDS banks and the cooperative loads and stores conflict. Cooperative matrix loads and
// stores need a stride that is a multiple of 16 bytes (VUID-RuntimeSpirv-OpCooperativeMatrixLoadKHR-
// 08986), so 12: 48 bytes, rows spread over 8 bank groups instead of 4.
constexpr u32 HmmaTileStride = 12;

// One HMMA.16816.F16 (or .1688 with zero upper halves) of a 32-lane warp on 16x16x16 matrices: the
// NVIDIA fragments go to row-major A, column-major B (columns 8-15 zero) and row-major C tiles in
// shared memory, one cooperative-matrix multiply-add replaces the per-lane emulation, and each lane
// reads its two D words back from where it wrote C. With 8-row matrices (Intel Xe2's 8x16x16) it is
// one transposed product.
Id EmitCooperativeTensorMulAdd(EmitContext& ctx, const CooperativeHmmaTypes& types,
                               u32 scratch_word, const IR::Inst& inst, Id a, Id b, Id c) {
    // A chained accumulator stays a matrix (its source kept D as one), and a zero accumulator is a
    // constant matrix: neither goes through the C tile. A D that only feeds the next C is not
    // stored and read back.
    const IR::Inst* chained_source{ChainedAccumulatorSource(inst)};
    if (chained_source && !ctx.hmma_chained_results.contains(chained_source)) {
        chained_source = nullptr;
    }
    const bool zero_c{!chained_source && HasZeroAccumulator(inst)};
    const bool keep_d_matrix{ctx.hmma_chained_results.contains(&inst)};
    // The second of a pair was computed with the first.
    if (const auto paired = ctx.hmma_paired_results.find(&inst);
        paired != ctx.hmma_paired_results.end()) {
        return paired->second;
    }
    if (ctx.hmma_pair_seconds.contains(&inst)) {
        throw LogicError("Second HMMA of a pair emitted before its first");
    }
    const IR::Inst* partner{};
    if (const auto pair = ctx.hmma_pairs.find(&inst); pair != ctx.hmma_pairs.end()) {
        partner = pair->second;
    }
    const Id u32ty = ctx.U32[1];
    const auto imm = [&](u32 value) { return ctx.Const(value); };
    const auto add = [&](Id lhs, Id rhs) { return ctx.OpIAdd(u32ty, lhs, rhs); };
    const Id lane = ctx.OpBitwiseAnd(u32ty, ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id),
                                     imm(31));
    const Id subgroup = ctx.OpLoad(u32ty, ctx.tensor_subgroup_id);
    const u32 row = HmmaTileStride;
    const Id base = add(imm(scratch_word), ctx.OpIMul(u32ty, subgroup, imm(48 * row)));
    const Id tile_a = base;
    const Id tile_b = add(base, imm(16 * row));
    const Id tile_c = add(base, imm(32 * row));
    const Id g = ctx.OpShiftRightLogical(u32ty, lane, imm(2));
    const Id t = ctx.OpBitwiseAnd(u32ty, lane, imm(3));
    // Word of (row, first column pair) in a 16x16 fp16 tile with 8 words a row/column.
    const Id row_lo = add(ctx.OpIMul(u32ty, g, imm(row)), t); // row g,   cols 2t
    const Id row_hi = add(row_lo, imm(8 * row));               // row g+8, cols 2t
    const auto store = [&](Id tile, Id word, Id value) {
        ctx.StoreShared(SharedWord(ctx, add(tile, word)), value);
    };
    // An operand holding the same data as an earlier multiply-add's (FindHmmaOperandSources) takes
    // that one's matrix.
    std::array<std::optional<Id>, 2> reused{};
    if (const auto found = ctx.hmma_operand_sources.find(&inst);
        found != ctx.hmma_operand_sources.end()) {
        for (size_t operand = 0; operand < 2; ++operand) {
            if (const IR::Inst* const source = found->second[operand]) {
                const auto matrices = ctx.hmma_operand_matrices.find(source);
                if (matrices == ctx.hmma_operand_matrices.end()) {
                    throw LogicError("HMMA operand reused before its source was emitted");
                }
                reused[operand] = matrices->second[operand];
            }
        }
    }
    if (!reused[0]) {
        store(tile_a, row_lo, ctx.OpCompositeExtract(u32ty, a, 0));
        store(tile_a, row_hi, ctx.OpCompositeExtract(u32ty, a, 1));
        store(tile_a, add(row_lo, imm(4)), ctx.OpCompositeExtract(u32ty, a, 2));
        store(tile_a, add(row_hi, imm(4)), ctx.OpCompositeExtract(u32ty, a, 3));
    }
    if (!reused[1]) {
        // B column g holds k pairs t (b0) and t+4 (b1). The 16x16x16 product reads columns 8-15
        // too (holding either a paired partner's B or zeros); the transposed 8x16x16 product reads
        // only columns 0-7.
        store(tile_b, row_lo, ctx.OpCompositeExtract(u32ty, b, 0));
        store(tile_b, add(row_lo, imm(4)), ctx.OpCompositeExtract(u32ty, b, 1));
        if (types.rows == 16) {
            if (partner) {
                // Columns 8-15 hold the partner's B, column g + 8 as column g above.
                const IR::Inst* const partner_b{partner->Arg(1).InstRecursive()};
                store(tile_b, row_hi, ctx.Def(partner_b->Arg(0)));
                store(tile_b, add(row_hi, imm(4)), ctx.Def(partner_b->Arg(1)));
            } else {
                store(tile_b, row_hi, ctx.u32_zero_value);
                store(tile_b, add(row_hi, imm(4)), ctx.u32_zero_value);
            }
        }
    }
    const bool c_from_tile{!chained_source && !zero_c};
    if (c_from_tile) {
        store(tile_c, row_lo, ctx.OpCompositeExtract(u32ty, c, 0));
        store(tile_c, row_hi, ctx.OpCompositeExtract(u32ty, c, 1));
    }
    SubgroupBarrier(ctx);
    const Id stride = imm(row);
    const auto visible = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerVisible);
    const auto available = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerAvailable);
    // OpCooperativeMatrixLoadKHR %type %pointer %layout %stride %memory_operands after
    // PatchCooperativeHmma.
    const auto load = [&](Id type, Id tile, u32 layout) {
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{imm(layout).value, stride.value,
                                                                 visible[0], visible[1]};
        return ctx.OpLoad(type, SharedWord(ctx, tile),
                          std::span<const Sirit::MemoryAccessLiteral>(operands));
    };
    const bool transposed = types.rows != 16;
    const u32 acc_layout = transposed ? LayoutColumnMajor : LayoutRowMajor;
    // Intel Xe2's 8x16x16: transposed, the 16x8 product is a single 8x16 one,
    // D^T = B^T A^T + C^T. Each tile read in the other order is its transpose: B's columns
    // 0-7 are the rows of B^T (matrix_a), A's rows the columns of A^T (matrix_b), and C's rows
    // the columns of C^T. Operand slots in hmma_operand_matrices stay indexed by guest (A, B).
    const Id operand_a =
        reused[0] ? *reused[0]
                  : load(transposed ? types.matrix_b : types.matrix_a, tile_a,
                         transposed ? LayoutColumnMajor : LayoutRowMajor);
    const Id operand_b =
        reused[1] ? *reused[1]
                  : load(transposed ? types.matrix_a : types.matrix_b, tile_b,
                         transposed ? LayoutRowMajor : LayoutColumnMajor);
    ctx.hmma_operand_matrices.insert_or_assign(&inst, std::array<Id, 2>{operand_a, operand_b});
    const Id matrix_lhs = transposed ? operand_b : operand_a;
    const Id matrix_rhs = transposed ? operand_a : operand_b;
    Id matrix_c;
    if (chained_source) {
        const auto found{ctx.hmma_result_matrices.find(chained_source)};
        if (found == ctx.hmma_result_matrices.end()) {
            throw LogicError("Chained HMMA accumulator emitted before its source");
        }
        matrix_c = found->second;
    } else if (zero_c) {
        const Id zero_half{ctx.OpCompositeExtract(
            types.float16, ctx.OpBitcast(types.float16x2, ctx.u32_zero_value), 0U)};
        // A cooperative matrix constructed from one scalar holds it in every element.
        matrix_c = ctx.OpCompositeConstruct(types.matrix_c, zero_half);
    } else {
        matrix_c = load(types.matrix_c, tile_c, acc_layout);
    }
    // OpCooperativeMatrixMulAddKHR and OpCooperativeMatrixStoreKHR %pointer %object %layout
    // %stride %memory_operands after PatchCooperativeHmma.
    const Id matrix_d = ctx.OpSelect(types.matrix_c, matrix_lhs, matrix_rhs, matrix_c);
    if (keep_d_matrix) {
        // A pair's matrix holds both accumulators: its continuations are a pair as well.
        ctx.hmma_result_matrices.emplace(&inst, matrix_d);
        if (partner) {
            ctx.hmma_paired_results.emplace(partner, ctx.OpUndef(ctx.U32[2]));
        }
        // The next multiply-add's stores must not overtake this one's loads.
        SubgroupBarrier(ctx);
        return ctx.OpUndef(ctx.U32[2]);
    }
    const std::array<Sirit::MemoryAccessLiteral, 4> store_operands{
        imm(acc_layout).value, stride.value, available[0], available[1]};
    ctx.OpStore(SharedWord(ctx, tile_c), matrix_d,
                std::span<const Sirit::MemoryAccessLiteral>(store_operands));
    SubgroupBarrier(ctx);
    const Id d0 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, row_lo)));
    const Id d1 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, row_hi)));
    if (partner) {
        // The partner's D is in columns 8-15.
        const Id p0 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, add(row_lo, imm(4)))));
        const Id p1 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, add(row_hi, imm(4)))));
        ctx.hmma_paired_results.emplace(partner, ctx.OpCompositeConstruct(ctx.U32[2], p0, p1));
    }
    return ctx.OpCompositeConstruct(ctx.U32[2], d0, d1);
}

constexpr u32 TileScratchWords = 256;

// The warp's scratch for the 8x8 tile lowering, which always runs under the Vulkan memory model.
struct TileScratch {
    Id u32_type;
    Id u32x2_type;
    Id lane; ///< The lane in its warp
    Id base; ///< The warp's first scratch word
    std::function<Id(Id)> word_pointer;
};

// One HMMA.16816.F16 (or .1688 with zero upper halves) of a 32-lane warp on 8x8x8 matrices. The
// fragments go to shared memory as for 16x16x16 (A row-major 16x16 at word 0, B column-major 16x8
// at 128, C row-major 16x8 at 192), and each 8-row half of D is two multiply-adds of 8x8 tiles.
// HMMA.F16 adds the 8 products of a K=8 group to C and rounds once to fp16, k 0-7 then k 8-15,
// where an fp16 tile's multiply-add rounds after every product (Apple's simdgroup_half8x8). So each
// group accumulates in fp32, rounded to fp16 between the two.
Id EmitCooperativeTileMulAdd(Sirit::Module& module, const CooperativeHmmaTypes& types,
                             const TileScratch& scratch, Id a, Id b, Id c) {
    const Id u32ty = scratch.u32_type;
    const auto imm = [&](u32 value) { return module.Constant(u32ty, value); };
    const auto add = [&](Id lhs, Id rhs) { return module.OpIAdd(u32ty, lhs, rhs); };
    const Id workgroup = imm(static_cast<u32>(spv::Scope::Workgroup));
    const Id subgroup = imm(static_cast<u32>(spv::Scope::Subgroup));
    const auto access = [&](spv::MemoryAccessMask availability) {
        return std::array<Sirit::MemoryAccessLiteral, 2>{
            availability | spv::MemoryAccessMask::NonPrivatePointer, workgroup.value};
    };
    const auto visible = access(spv::MemoryAccessMask::MakePointerVisible);
    const auto available = access(spv::MemoryAccessMask::MakePointerAvailable);
    const auto barrier = [&] {
        module.OpControlBarrier(
            subgroup, subgroup,
            imm(static_cast<u32>(spv::MemorySemanticsMask::AcquireRelease |
                                 spv::MemorySemanticsMask::WorkgroupMemory |
                                 spv::MemorySemanticsMask::MakeAvailable |
                                 spv::MemorySemanticsMask::MakeVisible)));
    };
    const Id tile_a = scratch.base;
    const Id tile_b = add(scratch.base, imm(128));
    const Id tile_c = add(scratch.base, imm(192));
    const Id g = module.OpShiftRightLogical(u32ty, scratch.lane, imm(2));
    const Id t = module.OpBitwiseAnd(u32ty, scratch.lane, imm(3));
    // Row g, columns 2t and 2t+1, in rows of 8 words (A, and B's columns) and of 4 words (C).
    const Id row = add(module.OpShiftLeftLogical(u32ty, g, imm(3)), t);
    const Id row_c = add(module.OpShiftLeftLogical(u32ty, g, imm(2)), t);
    const auto store = [&](Id tile, Id word, Id value) {
        module.OpStore(scratch.word_pointer(add(tile, word)), value,
                       std::span<const Sirit::MemoryAccessLiteral>(available));
    };
    const auto word = [&](Id vector, u32 index) {
        return module.OpCompositeExtract(u32ty, vector, index);
    };
    store(tile_a, row, word(a, 0));
    store(tile_a, add(row, imm(64)), word(a, 1));
    store(tile_a, add(row, imm(4)), word(a, 2));
    store(tile_a, add(row, imm(68)), word(a, 3));
    store(tile_b, row, word(b, 0));
    store(tile_b, add(row, imm(4)), word(b, 1));
    store(tile_c, row_c, word(c, 0));
    store(tile_c, add(row_c, imm(32)), word(c, 1));
    barrier();
    // OpCooperativeMatrixLoadKHR %type %pointer %layout %stride %memory_operands and
    // OpCooperativeMatrixStoreKHR %pointer %object %layout %stride %memory_operands after
    // PatchCooperativeHmma. Strides count words.
    const auto load = [&](Id type, Id tile, u32 offset, u32 layout, u32 stride) {
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{
            imm(layout).value, imm(stride).value, visible[0], visible[1]};
        return module.OpLoad(type, scratch.word_pointer(add(tile, imm(offset))),
                             std::span<const Sirit::MemoryAccessLiteral>(operands));
    };
    std::array<Id, 2> matrix_b;
    for (u32 group = 0; group < 2; ++group) {
        matrix_b[group] = load(types.matrix_b, tile_b, group * 4, LayoutColumnMajor, 8);
    }
    for (u32 half = 0; half < 2; ++half) {
        const Id c_tile = load(types.matrix_c, tile_c, half * 32, LayoutRowMajor, 4);
        Id accumulator = module.OpFConvert(types.matrix_f32, c_tile);
        for (u32 group = 0; group < 2; ++group) {
            const Id a_tile =
                load(types.matrix_a, tile_a, half * 64 + group * 4, LayoutRowMajor, 8);
            if (group == 1) {
                accumulator = module.OpFConvert(types.matrix_f32,
                                                module.OpFConvert(types.matrix_c, accumulator));
            }
            // OpCooperativeMatrixMulAddKHR after PatchCooperativeHmma.
            accumulator = module.OpSelect(types.product, a_tile, matrix_b[group], accumulator);
        }
        const Id d_tile = module.OpFConvert(types.matrix_c, accumulator);
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{
            imm(LayoutRowMajor).value, imm(4).value, available[0], available[1]};
        module.OpStore(scratch.word_pointer(add(tile_c, imm(half * 32))), d_tile,
                       std::span<const Sirit::MemoryAccessLiteral>(operands));
    }
    barrier();
    const auto read = [&](Id word_index) {
        return module.OpLoad(u32ty, scratch.word_pointer(add(tile_c, word_index)),
                             std::span<const Sirit::MemoryAccessLiteral>(visible));
    };
    return module.OpCompositeConstruct(scratch.u32x2_type, read(row_c),
                                       read(add(row_c, imm(32))));
}
} // Anonymous namespace

bool UsesCooperativeHmma(const Profile& profile, const IR::Program& program) {
    if (!profile.support_cooperative_hmma || !SupportsCooperativeHmma(program)) {
        return false;
    }
    for (const auto* block : program.post_order_blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                const u32 depth = inst.Flags<u32>();
                if (depth == 8 || depth == 16) {
                    return true;
                }
            }
        }
    }
    return false;
}

namespace {
bool HasUniformMatrixCalls(const IR::Program& program);
} // Anonymous namespace

std::optional<u32> ReserveCooperativeHmmaScratch(const Profile& profile, IR::Program& program) {
    const bool tiles = profile.support_cooperative_hmma_8x8x8;
    if ((!profile.support_cooperative_hmma_16x16x16 && !profile.support_cooperative_hmma_8x16x16 &&
         !tiles) ||
        !SupportsCooperativeHmma(program)) {
        return std::nullopt;
    }
    bool has_hmma{};
    for (const auto* block : program.post_order_blocks) {
        for (const auto& inst : block->Instructions()) {
            has_hmma |= inst.GetOpcode() == IR::Opcode::TensorMulAdd;
        }
    }
    // Metal's simdgroup matrices need the whole SIMD-group in uniform control flow: keep HMMAs
    // inside an If or after a loop on the emulation, as the staged software helper does.
    if (!has_hmma || (tiles && !HasUniformMatrixCalls(program))) {
        return std::nullopt;
    }
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const u32 subgroups = invocations / GUEST_WARP_LANES;
    const u32 scratch_offset = (program.shared_memory_size + 15U) & ~15U;
    const u32 total = scratch_offset + subgroups * (tiles ? TileScratchWords : 48U * HmmaTileStride) * 4U;
    // Past the device limit the pipeline would fail to build: keep the emulation.
    if (profile.max_compute_shared_memory_size != 0 &&
        total > profile.max_compute_shared_memory_size) {
        return std::nullopt;
    }
    program.shared_memory_size = total;
    return scratch_offset / 4U;
}

namespace {
// Every opcode that writes shared memory or synchronizes the workgroup: a shared-memory word read
// before one of these may differ from the same word read after it.
bool WritesSharedMemoryOrSynchronizes(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::WriteSharedU8:
    case IR::Opcode::WriteSharedU16:
    case IR::Opcode::WriteSharedU32:
    case IR::Opcode::WriteSharedU64:
    case IR::Opcode::WriteSharedU128:
    case IR::Opcode::SharedAtomicIAdd32:
    case IR::Opcode::SharedAtomicSMin32:
    case IR::Opcode::SharedAtomicUMin32:
    case IR::Opcode::SharedAtomicSMax32:
    case IR::Opcode::SharedAtomicUMax32:
    case IR::Opcode::SharedAtomicInc32:
    case IR::Opcode::SharedAtomicDec32:
    case IR::Opcode::SharedAtomicAnd32:
    case IR::Opcode::SharedAtomicOr32:
    case IR::Opcode::SharedAtomicXor32:
    case IR::Opcode::SharedAtomicExchange32:
    case IR::Opcode::SharedAtomicCompareExchange32:
    case IR::Opcode::SharedAtomicExchange64:
    case IR::Opcode::SharedAtomicExchange32x2:
    case IR::Opcode::Barrier:
    case IR::Opcode::VotedBarrier:
    case IR::Opcode::BarrierVoteInit:
    case IR::Opcode::BarrierVote:
    case IR::Opcode::WorkgroupMemoryBarrier:
    case IR::Opcode::DeviceMemoryBarrier:
    case IR::Opcode::WarpSharedMemoryBarrier:
        return true;
    default:
        return false;
    }
}

// Each shared-memory load's epoch: loads of one address with the same epoch read the same word
// (same block, no shared-memory write or barrier between them). Keyed by when the load executes,
// not by when the multiply-add that uses it does.
using LoadEpochs = std::unordered_map<const IR::Inst*, u64>;

LoadEpochs FindLoadEpochs(const IR::Program& program) {
    LoadEpochs epochs;
    u64 epoch{};
    for (const auto* block : program.blocks) {
        ++epoch; // loads in different blocks never match
        for (const auto& inst : block->Instructions()) {
            if (WritesSharedMemoryOrSynchronizes(inst.GetOpcode())) {
                ++epoch;
            } else if (inst.GetOpcode() == IR::Opcode::LoadSharedU32) {
                epochs.emplace(&inst, epoch);
            }
        }
    }
    return epochs;
}

// What an HMMA operand word holds, as far as can be proven equal across instructions: a word of
// a multiply-add's D, a shared-memory word read at the same address in the same load epoch, a
// constant, or else the instruction itself.
using OperandWordKey = std::array<u64, 4>;

OperandWordKey KeyOfOperandWord(const IR::Value& word, const LoadEpochs& load_epochs) {
    if (word.IsImmediate()) {
        return {0, word.U32(), 0, 0};
    }
    const IR::Inst* const inst{word.InstRecursive()};
    if (inst->GetOpcode() == IR::Opcode::CompositeExtractU32x2 && !inst->Arg(0).IsImmediate() &&
        inst->Arg(1).IsImmediate()) {
        const IR::Inst* const source{inst->Arg(0).InstRecursive()};
        if (source->GetOpcode() == IR::Opcode::TensorMulAdd) {
            return {1, reinterpret_cast<u64>(source), inst->Arg(1).U32(), 0};
        }
    }
    if (inst->GetOpcode() == IR::Opcode::LoadSharedU32) {
        const IR::Value address{inst->Arg(0)};
        const u64 epoch{load_epochs.at(inst)};
        return address.IsImmediate()
                   ? OperandWordKey{2, address.U32(), epoch, 0}
                   : OperandWordKey{3, reinterpret_cast<u64>(address.InstRecursive()), epoch, 0};
    }
    return {4, reinterpret_cast<u64>(inst), 0, 0};
}

std::optional<std::vector<OperandWordKey>> KeyOfOperand(const IR::Value& operand, size_t words,
                                                        const LoadEpochs& load_epochs) {
    if (operand.IsImmediate()) {
        return std::nullopt;
    }
    const IR::Inst* const construct{operand.InstRecursive()};
    const IR::Opcode expected{words == 4 ? IR::Opcode::CompositeConstructU32x4
                                         : IR::Opcode::CompositeConstructU32x2};
    if (construct->GetOpcode() != expected) {
        return std::nullopt;
    }
    std::vector<OperandWordKey> key;
    for (size_t word = 0; word < words; ++word) {
        key.push_back(KeyOfOperandWord(construct->Arg(word), load_epochs));
    }
    return key;
}
} // Anonymous namespace

std::unordered_map<const IR::Inst*, const IR::Inst*> FindHmmaPairs(
    const IR::Program& program, const std::unordered_set<const IR::Inst*>& chained_results) {
    const LoadEpochs load_epochs{FindLoadEpochs(program)};
    std::unordered_map<const IR::Inst*, const IR::Inst*> pairs;
    // A chained accumulator's source and the multiply-add that continues it.
    std::unordered_map<const IR::Inst*, const IR::Inst*> chained_source_of, continuation_of;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd) {
                continue;
            }
            if (const IR::Inst* const source = ChainedAccumulatorSource(inst);
                source && chained_results.contains(source)) {
                chained_source_of.emplace(&inst, source);
                continuation_of.emplace(source, &inst);
            }
        }
    }
    for (const auto* block : program.blocks) {
        std::unordered_map<const IR::Inst*, size_t> position;
        std::map<std::vector<OperandWordKey>, std::vector<const IR::Inst*>> waiting;
        size_t index{};
        for (const auto& inst : block->Instructions()) {
            position.emplace(&inst, index++);
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() != 16 ||
                inst.Arg(1).IsImmediate()) {
                continue;
            }
            const auto key{KeyOfOperand(inst.Arg(0), 4, load_epochs)};
            if (!key) {
                continue;
            }
            const auto source = chained_source_of.find(&inst);
            const bool zero_c{source == chained_source_of.end() && HasZeroAccumulator(inst)};
            if (source == chained_source_of.end() && !zero_c) {
                // Its C goes through the tile, one accumulator a tile.
                continue;
            }
            const bool keeps_d{chained_results.contains(&inst)};
            auto& candidates = waiting[*key];
            const IR::Inst* const b_construct{inst.Arg(1).InstRecursive()};
            for (auto it = candidates.begin(); it != candidates.end(); ++it) {
                const IR::Inst* const first{*it};
                // Both start from zero, or continue the two halves of one pair.
                const auto first_source = chained_source_of.find(first);
                if (zero_c != (first_source == chained_source_of.end())) {
                    continue;
                }
                if (!zero_c) {
                    const auto pair = pairs.find(first_source->second);
                    if (pair == pairs.end() || pair->second != source->second) {
                        continue;
                    }
                }
                // Both keep D as a matrix (their continuations must pair too), or neither.
                if (keeps_d != chained_results.contains(first)) {
                    continue;
                }
                // The first emits both, so this one's B words must be defined before it: earlier
                // in the block, or in a block that dominates it.
                const size_t first_position{position.at(first)};
                bool defined_before{b_construct->GetOpcode() ==
                                    IR::Opcode::CompositeConstructU32x2};
                for (u32 word = 0; defined_before && word < 2; ++word) {
                    const IR::Value value{b_construct->Arg(word)};
                    if (value.IsImmediate()) {
                        continue;
                    }
                    const auto at = position.find(value.InstRecursive());
                    defined_before = at == position.end() || at->second < first_position;
                }
                if (!defined_before) {
                    continue;
                }
                pairs.emplace(first, &inst);
                candidates.erase(it);
                goto paired;
            }
            candidates.push_back(&inst);
        paired:;
        }
    }
    // A pair that keeps D as a matrix needs its continuations paired with each other; drop pairs
    // whose continuations aren't (and then the pairs that continue those), until none change.
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = pairs.begin(); it != pairs.end();) {
            const auto [first, second] = *it;
            bool keep{true};
            if (chained_results.contains(first)) {
                const auto next = pairs.find(continuation_of.at(first));
                keep = next != pairs.end() && next->second == continuation_of.at(second);
            }
            if (const auto source = chained_source_of.find(first);
                keep && source != chained_source_of.end()) {
                const auto previous = pairs.find(source->second);
                keep = previous != pairs.end() && previous->second == chained_source_of.at(second);
            }
            if (keep) {
                ++it;
            } else {
                it = pairs.erase(it);
                changed = true;
            }
        }
    }
    return pairs;
}

std::unordered_map<const IR::Inst*, std::array<const IR::Inst*, 2>> FindHmmaOperandSources(
    const IR::Program& program, const std::unordered_map<const IR::Inst*, const IR::Inst*>& pairs) {
    const LoadEpochs load_epochs{FindLoadEpochs(program)};
    std::unordered_map<const IR::Inst*, std::array<const IR::Inst*, 2>> sources;
    std::unordered_set<const IR::Inst*> seconds;
    for (const auto& [first, second] : pairs) {
        seconds.insert(second);
    }
    for (const auto* block : program.blocks) {
        // Operands repeat within a block: the first multiply-add with each A and each B.
        std::array<std::map<std::vector<OperandWordKey>, const IR::Inst*>, 2> first;
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd) {
                continue;
            }
            if (seconds.contains(&inst)) {
                // Computed with the first of its pair.
                continue;
            }
            const auto pair = pairs.find(&inst);
            for (size_t operand = 0; operand < 2; ++operand) {
                auto key{KeyOfOperand(inst.Arg(operand), operand == 0 ? 4 : 2, load_epochs)};
                if (!key) {
                    continue;
                }
                if (operand == 1) {
                    // A pair's B matrix holds both B: it matches only the same two.
                    if (pair == pairs.end()) {
                        key->push_back({5, 0, 0, 0});
                    } else {
                        const auto partner_key{KeyOfOperand(pair->second->Arg(1), 2, load_epochs)};
                        if (!partner_key) {
                            continue;
                        }
                        key->insert(key->end(), partner_key->begin(), partner_key->end());
                    }
                }
                const auto [it, inserted] = first[operand].try_emplace(*key, &inst);
                if (!inserted && it->second->Flags<u32>() == inst.Flags<u32>()) {
                    auto& entry = sources.try_emplace(&inst, std::array<const IR::Inst*, 2>{})
                                      .first->second;
                    entry[operand] = it->second;
                }
            }
        }
    }
    return sources;
}

bool HmmaEmissionOrderHolds(
    const IR::Program& program, const std::unordered_set<const IR::Inst*>& chained_results,
    const std::unordered_map<const IR::Inst*, const IR::Inst*>& pairs,
    const std::unordered_map<const IR::Inst*, std::array<const IR::Inst*, 2>>& operand_sources) {
    std::unordered_set<const IR::Inst*> seconds;
    for (const auto& [first, second] : pairs) {
        seconds.insert(second);
    }
    // In emission order (Traverse): what each multiply-add takes from another must be emitted
    // first. The second of a pair is emitted with its first.
    std::unordered_set<const IR::Inst*> emitted;
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        if (node.type != IR::AbstractSyntaxNode::Type::Block) {
            continue;
        }
        for (const IR::Inst& inst : node.data.block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd) {
                continue;
            }
            if (seconds.contains(&inst)) {
                if (!emitted.contains(&inst)) {
                    return false;
                }
                continue;
            }
            if (const IR::Inst* const source = ChainedAccumulatorSource(inst);
                source && chained_results.contains(source) && !emitted.contains(source)) {
                return false;
            }
            if (const auto found = operand_sources.find(&inst); found != operand_sources.end()) {
                for (const IR::Inst* const source : found->second) {
                    if (source && !emitted.contains(source)) {
                        return false;
                    }
                }
            }
            emitted.insert(&inst);
            if (const auto pair = pairs.find(&inst); pair != pairs.end()) {
                emitted.insert(pair->second);
            }
        }
    }
    return true;
}

std::unordered_set<const IR::Inst*> FindChainedHmmaResults(const IR::Program& program) {
    std::unordered_set<const IR::Inst*> results;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd) {
                continue;
            }
            if (const IR::Inst* const source = ChainedAccumulatorSource(inst)) {
                results.insert(source);
            }
        }
    }
    return results;
}

namespace {
// Whether the entry point can request fp16 round-to-nearest-even and denorm preserve, so that an
// fp32 -> fp16 -> fp32 conversion rounds like the software rounding below. The two agree for
// every non-NaN fp32 input; a NaN stays a NaN.
bool CanRoundHalfNatively(const Profile& profile, const Info& info) {
    if (!profile.support_float_controls || profile.has_broken_fp16_float_controls ||
        !profile.support_fp16_rounding_rte || !profile.support_fp16_denorm_preserve ||
        !profile.fp16_float_controls_independent_of_fp32 || info.uses_fp16_denorms_flush) {
        return false;
    }
    if (profile.support_separate_denorm_behavior && profile.support_separate_rounding_mode) {
        return true;
    }
    // fp64 has to take the same modes, which match how the guest treats fp64 by default.
    return profile.fp16_float_controls_shared_with_fp64 && profile.support_fp64_rounding_rte &&
           profile.support_fp64_denorm_preserve;
}

// uvec4 a 32-lane subgroup in the software helpers' staging array: A's 16 rows and B's 8
// columns of 8 words, 2 uvec4 each.
constexpr u32 StagedVectorsPerWarp = 48;
constexpr u32 StagedColumnsVector = 32;

// Whether every HMMA sits at the top level of the structured program, so that every lane of a warp
// reaches the subgroup barriers of the staged helper. Calls inside an If, or after a loop, keep
// the shuffles. From Eglantine PR 758 (EDEN_NX2_HMMA_SHARED_B, unmerged).
bool HasUniformMatrixCalls(const IR::Program& program) {
    const IR::AbstractSyntaxNode* last_call{};
    for (const auto& node : program.syntax_list) {
        if (node.type != IR::AbstractSyntaxNode::Type::Block) {
            continue;
        }
        for (const auto& inst : node.data.block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                last_call = &node;
            }
        }
    }
    if (!last_call) {
        return false;
    }
    u32 nesting{};
    for (const auto& node : program.syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Block:
            if (nesting) {
                for (const auto& inst : node.data.block->Instructions()) {
                    if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                        return false;
                    }
                }
            }
            if (&node == last_call) {
                return nesting == 0;
            }
            break;
        case IR::AbstractSyntaxNode::Type::If:
            ++nesting;
            break;
        case IR::AbstractSyntaxNode::Type::EndIf:
            if (nesting == 0) {
                return false;
            }
            --nesting;
            break;
        default:
            return false;
        }
    }
    return false;
}

// Whether the software helpers read their operands from a staging array in shared memory: each
// lane stores its six fragment words and reads the rows and columns it multiplies as four uvec4 a
// K=8 group, where 32 subgroup shuffles a call cost more (Apple GPUs: Ocarina's output network
// takes 47 ms through shuffles, 8 ms staged). Each warp must be one 32-lane subgroup, and a module
// with explicit workgroup layout would need the array in its Block layout, which no such host
// needs yet.
bool UsesStagedSoftwareHmma(const EmitContext& ctx, const IR::Program& program) {
    if (!ctx.profile.software_hmma_through_shared_memory || program.stage != Stage::Compute ||
        ctx.profile.max_subgroup_size != GUEST_WARP_LANES || ctx.uses_explicit_workgroup_layout ||
        program.workgroup_size[0] == 0 || program.workgroup_size[0] % GUEST_WARP_LANES != 0) {
        return false;
    }
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const u32 stage_bytes = invocations / GUEST_WARP_LANES * StagedVectorsPerWarp * 16;
    if (ctx.profile.max_compute_shared_memory_size != 0 &&
        program.shared_memory_size + stage_bytes > ctx.profile.max_compute_shared_memory_size) {
        return false;
    }
    return HasUniformMatrixCalls(program);
}

void DefineSoftwareHmmaStage(EmitContext& ctx, const IR::Program& program) {
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const Id array = ctx.TypeArray(
        ctx.U32[4], ctx.Const(invocations / GUEST_WARP_LANES * StagedVectorsPerWarp));
    ctx.software_hmma_stage = ctx.AddGlobalVariable(
        ctx.TypePointer(spv::StorageClass::Workgroup, array), spv::StorageClass::Workgroup);
    ctx.Name(ctx.software_hmma_stage, "hmma_stage");
    if (ctx.profile.supported_spirv >= 0x00010400) {
        ctx.interfaces.push_back(ctx.software_hmma_stage);
    }
    const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
    ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
    ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
    ctx.interfaces.push_back(ctx.tensor_subgroup_id);
}
} // Anonymous namespace

void DefineSoftwareMatrixFunctions(EmitContext& ctx, const IR::Program& program) {
    if (ctx.tensor_scratch_word) {
        ctx.cooperative_hmma =
            ctx.profile.support_cooperative_hmma_8x8x8
                ? DefineCooperativeHmmaTileTypes(ctx, ctx.U32[1], ctx.profile.supported_spirv)
                : DefineCooperativeHmmaTypes(
                      ctx, ctx.U32[1], ctx.profile.support_cooperative_hmma_16x16x16 ? 16 : 8, 16,
                      ctx.profile.supported_spirv);
        ctx.tensor_scratch_warps = program.workgroup_size[0] * program.workgroup_size[1] *
                                   program.workgroup_size[2] / GUEST_WARP_LANES;
        ctx.AddCapability(spv::Capability::GroupNonUniform);
        const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
        ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
        ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
        ctx.interfaces.push_back(ctx.tensor_subgroup_id);
        return;
    }
    if (UsesCooperativeHmma(ctx.profile, program)) {
        ctx.cooperative_hmma =
            DefineCooperativeHmmaTypes(ctx, ctx.U32[1], 16, 8, ctx.profile.supported_spirv);
    }
    // The software functions need inputs the info pass declares from the instructions it visits:
    // those of the blocks the program reaches. A block after a call that never returns can stay
    // in the program unreached; the emitter refuses the program at the block taken out before it
    // ("Block removed from the program").
    std::array<bool, 2> needed{};
    for (const auto* block : program.post_order_blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() == 0) continue;
            const u32 depth = inst.Flags<u32>();
            if (depth != 8 && depth != 16) throw LogicError("Invalid software HMMA depth");
            if (ctx.cooperative_hmma) continue;
            needed[depth == 16] = true;
        }
    }
    const bool staged = (needed[0] || needed[1]) && UsesStagedSoftwareHmma(ctx, program);
    if (staged) {
        DefineSoftwareHmmaStage(ctx, program);
    }
    for (u32 variant = 0; variant < 2; ++variant) {
        if (!needed[variant]) continue;
        ctx.AddCapability(spv::Capability::GroupNonUniform);
        if (!staged) {
            ctx.AddCapability(spv::Capability::GroupNonUniformShuffle);
            if (!ctx.SupportsSubgroups() || ctx.profile.has_broken_spirv_subgroup_shuffle)
                throw NotImplementedException("Software HMMA requires subgroup shuffle support");
        } else if (!ctx.SupportsSubgroups()) {
            throw NotImplementedException("Software HMMA requires subgroup support");
        }
        const Id u32ty = ctx.U32[1], f32ty = ctx.F32[1];
        ctx.native_half_rounding = CanRoundHalfNatively(ctx.profile, program.info);
        const Id f16ty = ctx.native_half_rounding ? ctx.TypeFloat(16) : Id{};
        if (ctx.native_half_rounding) {
            ctx.AddCapability(spv::Capability::Float16);
        }
        const auto imm = [&](u32 v) { return ctx.Const(v); };
        const auto add = [&](Id a, Id b) { return ctx.OpIAdd(u32ty, a, b); };
        const auto and_ = [&](Id a, u32 b) { return ctx.OpBitwiseAnd(u32ty, a, imm(b)); };
        const auto unpack = [&](Id v) { return ctx.OpUnpackHalf2x16(ctx.F32[2], v); };
        const auto round_half = [&](Id value) {
            if (ctx.native_half_rounding) {
                // Without NoContraction, RADV folds the conversion pair away and nothing rounds.
                const Id half = ctx.OpFConvert(f16ty, value);
                ctx.Decorate(half, spv::Decoration::NoContraction);
                const Id widened = ctx.OpFConvert(f32ty, half);
                ctx.Decorate(widened, spv::Decoration::NoContraction);
                return widened;
            }
            // Do not express the intermediate rounding as unpack(pack(value)): drivers may
            // eliminate that round trip. Round normal significands explicitly, ties to even;
            // half subnormals lie on the exactly representable 2^-24 grid.
            const Id bits = ctx.OpBitcast(u32ty, value);
            const Id magnitude = and_(bits, 0x7fffffffU);
            const Id tie = and_(ctx.OpShiftRightLogical(u32ty, magnitude, imm(13)), 1);
            const Id rounded = and_(add(add(magnitude, imm(0xfff)), tie), ~0x1fffU);
            const Id normal = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, rounded, imm(0x47800000)), imm(0x7f800000), rounded);
            const Id scaled = ctx.OpFMul(f32ty, ctx.OpBitcast(f32ty, magnitude), ctx.Const(16777216.0f));
            const Id subnormal = ctx.OpBitcast(u32ty,
                ctx.OpFMul(f32ty, ctx.OpRoundEven(f32ty, scaled), ctx.Const(0x1p-24f)));
            const Id finite = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, magnitude, imm(0x38800000)), normal, subnormal);
            const Id result = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, magnitude, imm(0x7f800000)), magnitude, finite);
            return ctx.OpBitcast(f32ty, ctx.OpBitwiseOr(u32ty, result, and_(bits, 0x80000000)));
        };
        const Id type = ctx.TypeFunction(ctx.U32[2], ctx.U32[4], ctx.U32[2], ctx.U32[2]);
        const Id fn = ctx.OpFunction(ctx.U32[2], spv::FunctionControlMask::DontInline, type);
        ctx.software_matrix_functions[variant] = fn;
        const Id matrix_a = ctx.OpFunctionParameter(ctx.U32[4]);
        const Id matrix_b = ctx.OpFunctionParameter(ctx.U32[2]);
        const Id matrix_c = ctx.OpFunctionParameter(ctx.U32[2]);
        ctx.AddLabel();
        const Id counter = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, u32ty),
                                           spv::StorageClass::Function);
        std::array<Id, 4> accumulators;
        for (auto& acc : accumulators)
            acc = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, f32ty),
                                 spv::StorageClass::Function);
        std::array<Id, 8> inputs;
        for (u32 i = 0; i < 4; ++i)
            inputs[i] = ctx.OpCompositeExtract(u32ty, matrix_a, i);
        for (u32 i = 0; i < 2; ++i) {
            inputs[4 + i] = ctx.OpCompositeExtract(u32ty, matrix_b, i);
            inputs[6 + i] = ctx.OpCompositeExtract(u32ty, matrix_c, i);
        }
        for (u32 row = 0; row < 2; ++row) {
            const Id c = unpack(inputs[6 + row]);
            for (u32 col = 0; col < 2; ++col)
                ctx.OpStore(accumulators[row * 2 + col], ctx.OpCompositeExtract(f32ty, c, col));
        }
        ctx.OpStore(counter, imm(0));
        const Id lane = ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id);
        const Id warp_base = and_(lane, ~31U);
        const Id row_base = and_(lane, 28);
        const Id col_base = ctx.OpShiftLeftLogical(u32ty, and_(lane, 3), imm(3));
        const Id a_base = add(warp_base, row_base);
        const Id b_base = add(warp_base, col_base);
        // Staged: the first uvec4 of the rows this lane multiplies (g and g + 8) and of its
        // columns (2t and 2t + 1); the second holds the upper K=8 group.
        std::array<Id, 2> stage_rows{}, stage_columns{};
        const Id stage_u32 = staged ? ctx.TypePointer(spv::StorageClass::Workgroup, u32ty) : Id{};
        const Id stage_u32x4 =
            staged ? ctx.TypePointer(spv::StorageClass::Workgroup, ctx.U32[4]) : Id{};
        if (staged) {
            const Id g = ctx.OpShiftRightLogical(u32ty, row_base, imm(2));
            const Id t = and_(lane, 3);
            // The array holds one region per 32 invocations. A host running subgroups narrower
            // than 32 lanes would have more subgroups than regions, and SubgroupId would index past
            // the array; the ceiling turns that into wrong values in one pass instead of an
            // out-of-bounds workgroup access.
            const u32 warps = program.workgroup_size[0] * program.workgroup_size[1] *
                              program.workgroup_size[2] / GUEST_WARP_LANES;
            const Id warp = ctx.OpUMin(u32ty, ctx.OpLoad(u32ty, ctx.tensor_subgroup_id),
                                       imm(warps - 1));
            const Id base = ctx.OpIMul(u32ty, warp, imm(StagedVectorsPerWarp));
            stage_rows[0] = add(base, ctx.OpShiftLeftLogical(u32ty, g, imm(1)));
            stage_rows[1] = add(stage_rows[0], imm(16));
            stage_columns[0] = add(add(base, imm(StagedColumnsVector)),
                                   ctx.OpShiftLeftLogical(u32ty, t, imm(2)));
            stage_columns[1] = add(stage_columns[0], imm(2));
            // Lane (g, t) holds word t of A rows g and g + 8 for k 0-7 and 8-15, and of B column g.
            const Id own_column = add(stage_rows[0], imm(StagedColumnsVector));
            const std::array<std::pair<Id, Id>, 6> stores{{
                {stage_rows[0], inputs[0]},
                {stage_rows[1], inputs[1]},
                {add(stage_rows[0], imm(1)), inputs[2]},
                {add(stage_rows[1], imm(1)), inputs[3]},
                {own_column, inputs[4]},
                {add(own_column, imm(1)), inputs[5]},
            }};
            for (const auto& [vector, value] : stores) {
                ctx.StoreShared(ctx.OpAccessChain(stage_u32, ctx.software_hmma_stage, vector, t),
                                value);
            }
            SubgroupBarrier(ctx);
        }
        // Unrolling a K=8 group lets its shuffles overlap, which latency-bound small dispatches
        // need; unrolling all of K=16 raises register pressure and slows large dispatches.
        const auto emit_group = [&](auto pick, Id group) {
            std::array<Id, 2> rows{}, columns{};
            if (staged) {
                const auto load = [&](Id vector) {
                    return ctx.LoadShared(ctx.U32[4],
                                          ctx.OpAccessChain(stage_u32x4, ctx.software_hmma_stage,
                                                            add(vector, group)));
                };
                for (u32 i = 0; i < 2; ++i) {
                    rows[i] = load(stage_rows[i]);
                    columns[i] = load(stage_columns[i]);
                }
            }
            for (u32 component = 0; component < 4; ++component) {
                const Id b = staged ? Id{} : pick(inputs[4], inputs[5]);
                std::array<Id, 2> bs;
                for (u32 col = 0; col < 2; ++col)
                    bs[col] = unpack(staged ? ctx.OpCompositeExtract(u32ty, columns[col], component)
                                            : ctx.OpGroupNonUniformShuffle(
                                                  u32ty, imm(3), b,
                                                  add(b_base, imm(component + col * 4))));
                for (u32 row = 0; row < 2; ++row) {
                    const Id as = unpack(
                        staged ? ctx.OpCompositeExtract(u32ty, rows[row], component)
                               : ctx.OpGroupNonUniformShuffle(u32ty, imm(3),
                                                              pick(inputs[row], inputs[row + 2]),
                                                              add(a_base, imm(component))));
                    for (u32 col = 0; col < 2; ++col) {
                        Id value = ctx.OpLoad(f32ty, accumulators[row * 2 + col]);
                        for (u32 half = 0; half < 2; ++half) {
                            value = ctx.OpFma(f32ty, ctx.OpCompositeExtract(f32ty, as, half),
                                              ctx.OpCompositeExtract(f32ty, bs[col], half), value);
                            ctx.Decorate(value, spv::Decoration::NoContraction);
                        }
                        ctx.OpStore(accumulators[row * 2 + col], value);
                    }
                }
            }
            // HMMA.F16 rounds after each K=8 group, including the midpoint of K=16.
            for (const Id accumulator : accumulators)
                ctx.OpStore(accumulator, round_half(ctx.OpLoad(f32ty, accumulator)));
        };
        if (variant == 0) {
            emit_group([](Id low, Id) { return low; }, imm(0));
        } else {
            const Id header = ctx.OpLabel(), body = ctx.OpLabel(), next = ctx.OpLabel(),
                     end = ctx.OpLabel();
            ctx.OpBranch(header);
            ctx.AddLabel(header);
            const Id group = ctx.OpLoad(u32ty, counter);
            const Id more = ctx.OpULessThan(ctx.U1, group, imm(2));
            ctx.OpLoopMerge(end, next, spv::LoopControlMask::DontUnroll);
            ctx.OpBranchConditional(more, body, end);
            ctx.AddLabel(body);
            const Id upper = ctx.OpIEqual(ctx.U1, group, imm(1));
            emit_group([&](Id low, Id high) { return ctx.OpSelect(u32ty, upper, high, low); },
                       group);
            ctx.OpBranch(next);
            ctx.AddLabel(next);
            ctx.OpStore(counter, add(group, imm(1)));
            ctx.OpBranch(header);
            ctx.AddLabel(end);
        }
        if (staged) {
            // The next call's stores must not overtake this call's loads.
            SubgroupBarrier(ctx);
        }
        std::array<Id, 2> packed;
        for (u32 row = 0; row < 2; ++row)
            packed[row] = ctx.OpPackHalf2x16(u32ty, ctx.OpCompositeConstruct(ctx.F32[2],
                ctx.OpLoad(f32ty, accumulators[row * 2]), ctx.OpLoad(f32ty, accumulators[row * 2 + 1])));
        ctx.OpReturnValue(ctx.OpCompositeConstruct(ctx.U32[2], packed[0], packed[1]));
        ctx.OpFunctionEnd();
    }
}

Id EmitTensorMulAdd(EmitContext& ctx, IR::Inst* inst, Id a, Id b, Id c) {
    const u32 depth = inst->Flags<u32>();
    if (depth != 8 && depth != 16) {
        throw NotImplementedException("Unsupported matrix multiply depth");
    }
    if (ctx.tensor_scratch_word && ctx.cooperative_hmma->matrix_f32.value != 0) {
        const Id u32ty = ctx.U32[1];
        const Id lane = ctx.OpBitwiseAnd(u32ty, ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id),
                                         ctx.Const(31U));
        // One region per 32 invocations: subgroups narrower than that would index past the
        // scratch, and the ceiling turns that into wrong values instead (as the staged helper).
        const Id warp = ctx.OpUMin(u32ty, ctx.OpLoad(u32ty, ctx.tensor_subgroup_id),
                                   ctx.Const(ctx.tensor_scratch_warps - 1));
        const Id base = ctx.OpIAdd(u32ty, ctx.Const(*ctx.tensor_scratch_word),
                                   ctx.OpIMul(u32ty, warp, ctx.Const(TileScratchWords)));
        const TileScratch scratch{
            .u32_type = u32ty,
            .u32x2_type = ctx.U32[2],
            .lane = lane,
            .base = base,
            .word_pointer = [&](Id index) { return SharedWord(ctx, index); },
        };
        return EmitCooperativeTileMulAdd(ctx, *ctx.cooperative_hmma, scratch, a, b, c);
    }
    if (ctx.tensor_scratch_word) {
        return EmitCooperativeTensorMulAdd(ctx, *ctx.cooperative_hmma, *ctx.tensor_scratch_word,
                                           *inst, a, b, c);
    }
    if ((depth == 8 || depth == 16) && ctx.cooperative_hmma) {
        return EmitCooperativeHmma(ctx, *ctx.cooperative_hmma, ctx.U32[1], ctx.U32[2], a, b, c,
                                   depth);
    }
    const Id function{ctx.software_matrix_functions[depth == 16]};
    if (function.value == 0) {
        // DefineSoftwareMatrixFunctions defines one for every reached HMMA.
        throw LogicError("HMMA without a software matrix function");
    }
    return ctx.OpFunctionCall(ctx.U32[2], function, a, b, c);
}

void PatchCooperativeHmma(std::vector<u32>& code, const CooperativeHmmaTypes& types) {
    const auto is_matrix{[&](u32 id) {
        return id == types.matrix_a.value || id == types.matrix_b.value ||
               id == types.matrix_c.value ||
               (types.matrix_f32.value != 0 && id == types.matrix_f32.value);
    }};
    // Matrices a cooperative store may take: multiply-add results and conversions.
    std::vector<u32> products;
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count{code[offset] >> 16};
        if (word_count == 0) {
            return;
        }
        const auto opcode{static_cast<spv::Op>(code[offset] & 0xFFFFu)};
        std::optional<spv::Op> replacement;
        if (opcode == spv::Op::OpTypeStruct && is_matrix(code[offset + 1])) {
            replacement = spv::Op::OpTypeCooperativeMatrixKHR;
        } else if (opcode == spv::Op::OpSelect && code[offset + 1] == types.product.value) {
            replacement = spv::Op::OpCooperativeMatrixMulAddKHR;
            products.push_back(code[offset + 2]);
        } else if (opcode == spv::Op::OpFConvert && is_matrix(code[offset + 1])) {
            products.push_back(code[offset + 2]);
        } else if (opcode == spv::Op::OpLoad && is_matrix(code[offset + 1])) {
            replacement = spv::Op::OpCooperativeMatrixLoadKHR;
        } else if (opcode == spv::Op::OpStore && word_count == 7 &&
                   std::ranges::find(products, code[offset + 2]) != products.end()) {
            replacement = spv::Op::OpCooperativeMatrixStoreKHR;
        }
        if (replacement) {
            code[offset] = (code[offset] & 0xFFFF0000u) | static_cast<u32>(*replacement);
        }
        offset += word_count;
    }
}

std::vector<u32> EmitCooperativeHmmaTest(u32 spirv_version) {
    Sirit::Module module{spirv_version};
    module.AddCapability(spv::Capability::Shader);
    module.AddCapability(spv::Capability::GroupNonUniform);

    const Id void_type{module.TypeVoid()};
    const Id u32_type{module.TypeUInt(32)};
    const Id u32x2_type{module.TypeVector(u32_type, 2)};
    const Id u32x4_type{module.TypeVector(u32_type, 4)};
    const CooperativeHmmaTypes types{
        DefineCooperativeHmmaTypes(module, u32_type, 16, 8, spirv_version)};

    const Id words_type{module.TypeRuntimeArray(u32_type)};
    module.Decorate(words_type, spv::Decoration::ArrayStride, 4U);
    const Id block_type{module.TypeStruct(words_type)};
    module.Decorate(block_type, spv::Decoration::Block);
    module.MemberDecorate(block_type, 0U, spv::Decoration::Offset, 0U);
    const Id buffer{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::StorageBuffer, block_type),
        spv::StorageClass::StorageBuffer)};
    module.Decorate(buffer, spv::Decoration::DescriptorSet, 0U);
    module.Decorate(buffer, spv::Decoration::Binding, 0U);
    const Id lane_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input)};
    module.Decorate(lane_variable, spv::Decoration::BuiltIn,
                    spv::BuiltIn::SubgroupLocalInvocationId);
    const Id word_pointer{module.TypePointer(spv::StorageClass::StorageBuffer, u32_type)};
    const Id zero{module.Constant(u32_type, 0U)};

    const Id main{module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                    module.TypeFunction(void_type))};
    module.AddLabel();
    const Id base{module.OpIMul(u32_type, module.OpLoad(u32_type, lane_variable),
                                module.Constant(u32_type, COOPERATIVE_HMMA_TEST_LANE_WORDS))};
    const auto word_at{[&](u32 index) {
        return module.OpAccessChain(word_pointer, buffer, zero,
                                    module.OpIAdd(u32_type, base,
                                                  module.Constant(u32_type, index)));
    }};
    const auto load{[&](u32 index) { return module.OpLoad(u32_type, word_at(index)); }};
    const Id a{module.OpCompositeConstruct(u32x4_type, load(0), load(1), load(2), load(3))};
    const Id b{module.OpCompositeConstruct(u32x2_type, load(4), load(5))};
    const Id c{module.OpCompositeConstruct(u32x2_type, load(6), load(7))};
    const Id d{EmitCooperativeHmma(module, types, u32_type, u32x2_type, a, b, c)};
    module.OpStore(word_at(8), module.OpCompositeExtract(u32_type, d, 0U));
    module.OpStore(word_at(9), module.OpCompositeExtract(u32_type, d, 1U));
    module.OpReturn();
    module.OpFunctionEnd();

    // Since SPIR-V 1.4 the interface lists every global the entry point uses.
    std::vector<Id> interfaces{lane_variable};
    if (spirv_version >= 0x00010400U) {
        interfaces.push_back(buffer);
    }
    module.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main", interfaces);
    module.AddExecutionMode(main, spv::ExecutionMode::LocalSize, GUEST_WARP_LANES, 1U, 1U);

    std::vector<u32> code{module.Assemble()};
    PatchCooperativeHmma(code, types);
    return code;
}

std::vector<u32> EmitCooperativeHmmaTileTest(u32 spirv_version) {
    Sirit::Module module{spirv_version};
    module.AddCapability(spv::Capability::Shader);
    module.AddCapability(spv::Capability::GroupNonUniform);

    const Id void_type{module.TypeVoid()};
    const Id u32_type{module.TypeUInt(32)};
    const Id u32x2_type{module.TypeVector(u32_type, 2)};
    const Id u32x3_type{module.TypeVector(u32_type, 3)};
    const Id u32x4_type{module.TypeVector(u32_type, 4)};
    const CooperativeHmmaTypes types{DefineCooperativeHmmaTileTypes(module, u32_type,
                                                                    spirv_version)};

    const Id words_type{module.TypeRuntimeArray(u32_type)};
    module.Decorate(words_type, spv::Decoration::ArrayStride, 4U);
    const Id block_type{module.TypeStruct(words_type)};
    module.Decorate(block_type, spv::Decoration::Block);
    module.MemberDecorate(block_type, 0U, spv::Decoration::Offset, 0U);
    const Id buffer{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::StorageBuffer, block_type),
        spv::StorageClass::StorageBuffer)};
    module.Decorate(buffer, spv::Decoration::DescriptorSet, 0U);
    module.Decorate(buffer, spv::Decoration::Binding, 0U);
    const Id scratch_type{
        module.TypeArray(u32_type, module.Constant(u32_type, TileScratchWords))};
    const Id scratch_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Workgroup, scratch_type),
        spv::StorageClass::Workgroup)};
    const Id lane_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input)};
    module.Decorate(lane_variable, spv::Decoration::BuiltIn,
                    spv::BuiltIn::SubgroupLocalInvocationId);
    const Id workgroup_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32x3_type), spv::StorageClass::Input)};
    module.Decorate(workgroup_variable, spv::Decoration::BuiltIn, spv::BuiltIn::WorkgroupId);
    const Id word_pointer{module.TypePointer(spv::StorageClass::StorageBuffer, u32_type)};
    const Id scratch_pointer{module.TypePointer(spv::StorageClass::Workgroup, u32_type)};
    const Id zero{module.Constant(u32_type, 0U)};

    const Id main{module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                    module.TypeFunction(void_type))};
    module.AddLabel();
    const Id lane{module.OpLoad(u32_type, lane_variable)};
    const Id warp{
        module.OpCompositeExtract(u32_type, module.OpLoad(u32x3_type, workgroup_variable), 0U)};
    const Id base{module.OpIMul(
        u32_type,
        module.OpIAdd(u32_type, module.OpIMul(u32_type, warp, module.Constant(u32_type, 32U)),
                      lane),
        module.Constant(u32_type, COOPERATIVE_HMMA_TEST_LANE_WORDS))};
    const auto word_at{[&](u32 index) {
        return module.OpAccessChain(word_pointer, buffer, zero,
                                    module.OpIAdd(u32_type, base,
                                                  module.Constant(u32_type, index)));
    }};
    const auto load{[&](u32 index) { return module.OpLoad(u32_type, word_at(index)); }};
    const Id a{module.OpCompositeConstruct(u32x4_type, load(0), load(1), load(2), load(3))};
    const Id b{module.OpCompositeConstruct(u32x2_type, load(4), load(5))};
    const Id c{module.OpCompositeConstruct(u32x2_type, load(6), load(7))};
    const TileScratch scratch{
        .u32_type = u32_type,
        .u32x2_type = u32x2_type,
        .lane = lane,
        .base = zero,
        .word_pointer =
            [&](Id index) { return module.OpAccessChain(scratch_pointer, scratch_variable, index); },
    };
    const Id d{EmitCooperativeTileMulAdd(module, types, scratch, a, b, c)};
    module.OpStore(word_at(8), module.OpCompositeExtract(u32_type, d, 0U));
    module.OpStore(word_at(9), module.OpCompositeExtract(u32_type, d, 1U));
    module.OpReturn();
    module.OpFunctionEnd();

    std::vector<Id> interfaces{lane_variable, workgroup_variable};
    if (spirv_version >= 0x00010400U) {
        interfaces.push_back(buffer);
        interfaces.push_back(scratch_variable);
    }
    module.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main", interfaces);
    module.AddExecutionMode(main, spv::ExecutionMode::LocalSize, GUEST_WARP_LANES, 1U, 1U);

    std::vector<u32> code{module.Assemble()};
    PatchCooperativeHmma(code, types);
    return code;
}

} // namespace Shader::Backend::SPIRV
