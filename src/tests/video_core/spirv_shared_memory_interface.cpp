// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {
using namespace Shader;

constexpr u32 OpEntryPoint = 15;
constexpr u32 OpVariable = 59;
constexpr u32 StorageClassWorkgroup = 4;

/// The storage classes of the variables the module's entry point lists as its interface
std::vector<u32> InterfaceStorageClasses(const std::vector<u32>& code) {
    std::unordered_map<u32, u32> storage_classes;
    std::vector<u32> interface_ids;
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        REQUIRE(word_count > 0);
        REQUIRE(offset + word_count <= code.size());
        const u32 opcode = code[offset] & 0xffff;
        if (opcode == OpVariable) {
            storage_classes[code[offset + 2]] = code[offset + 3];
        } else if (opcode == OpEntryPoint) {
            // Execution model, function, then the name: words up to one with a zero last byte
            size_t word = offset + 3;
            while ((code[word] >> 24) != 0) {
                ++word;
            }
            interface_ids.assign(code.begin() + static_cast<std::ptrdiff_t>(word + 1),
                                 code.begin() + static_cast<std::ptrdiff_t>(offset + word_count));
        }
        offset += word_count;
    }
    std::vector<u32> result;
    for (const u32 id : interface_ids) {
        result.push_back(storage_classes.at(id));
    }
    return result;
}

std::vector<u32> EmitSharedMemoryProgram(u32 spirv_version, bool explicit_layout) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    ir.WriteShared(32, ir.Imm32(4), ir.LoadShared(32, false, ir.Imm32(0)));

    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {64, 1, 1};
    program.shared_memory_size = 256;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};

    Profile profile{};
    profile.supported_spirv = spirv_version;
    profile.support_explicit_workgroup_layout = explicit_layout;
    return Backend::SPIRV::EmitSPIRV(profile, program);
}
} // Anonymous namespace

TEST_CASE("Shared memory joins the entry point interface only from SPIR-V 1.4",
          "[spirv_emission]") {
    for (const bool explicit_layout : {false, true}) {
        CAPTURE(explicit_layout);
        // Before SPIR-V 1.4 the interface lists only Input and Output variables.
        for (const u32 storage_class :
             InterfaceStorageClasses(EmitSharedMemoryProgram(0x00010300, explicit_layout))) {
            CHECK(storage_class != StorageClassWorkgroup);
        }
        // From 1.4 it lists every global variable the entry point uses.
        bool listed = false;
        for (const u32 storage_class :
             InterfaceStorageClasses(EmitSharedMemoryProgram(0x00010400, explicit_layout))) {
            listed |= storage_class == StorageClassWorkgroup;
        }
        CHECK(listed);
    }
}
