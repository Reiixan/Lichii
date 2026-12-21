// SPDX-License-Identifier: GPL-3.0-or-later

// The capabilities an image type needs are declared with the type. A descriptor stays declared
// after dead code elimination has removed every instruction that used it, so the capabilities
// can't come from the instructions alone: a 1D texture needs Sampled1D, a 1D storage image
// Image1D, a storage texel buffer ImageBuffer (also when it is only read), and a storage image
// or texel buffer whose format the Shader capability doesn't cover StorageImageExtendedFormats.
// The programs are written by hand: one block, the descriptors, and at most one image read.

#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/abstract_syntax_list.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/modifiers.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

using Shader::ImageFormat;
using Shader::TextureType;

struct Declared {
    Shader::TextureDescriptors textures;
    Shader::ImageDescriptors images;
    Shader::ImageBufferDescriptors image_buffers;
    /// Emits an ImageRead of image buffer 0, the only instruction in the program.
    bool read_image_buffer = false;
};

std::vector<u32> Emit(const Declared& declared) {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool;
    Shader::IR::Block block{inst_pool};
    if (declared.read_image_buffer) {
        // The texture pass's form: ImageRead with the descriptor index in its flags.
        Shader::IR::TextureInstInfo info{};
        info.type.Assign(TextureType::Buffer);
        info.descriptor_index.Assign(0);
        info.image_format.Assign(declared.image_buffers.at(0).format);
        block.PrependNewInst(block.end(), Shader::IR::Opcode::ImageRead,
                             {Shader::IR::Value{u32{0}}, Shader::IR::Value{u32{0}}}, info.raw);
    }
    Shader::IR::Program program;
    program.stage = Shader::Stage::Fragment;
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    Shader::IR::AbstractSyntaxNode block_node{};
    block_node.type = Shader::IR::AbstractSyntaxNode::Type::Block;
    block_node.data.block = &block;
    Shader::IR::AbstractSyntaxNode return_node{};
    return_node.type = Shader::IR::AbstractSyntaxNode::Type::Return;
    program.syntax_list = {block_node, return_node};
    program.info.texture_descriptors = declared.textures;
    program.info.image_descriptors = declared.images;
    program.info.image_buffer_descriptors = declared.image_buffers;
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, program);
}

bool HasCapability(const std::vector<u32>& code, spv::Capability capability) {
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        if (word_count == 0) {
            break;
        }
        if ((code[offset] & 0xffff) == static_cast<u32>(spv::Op::OpCapability) &&
            code[offset + 1] == static_cast<u32>(capability)) {
            return true;
        }
        offset += word_count;
    }
    return false;
}

size_t CountOpcode(const std::vector<u32>& code, spv::Op opcode) {
    size_t count = 0;
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        if (word_count == 0) {
            break;
        }
        count += (code[offset] & 0xffff) == static_cast<u32>(opcode) ? 1 : 0;
        offset += word_count;
    }
    return count;
}

Shader::TextureDescriptor Texture(TextureType type) {
    return {.type = type, .count = 1};
}

Shader::ImageDescriptor Image(TextureType type, ImageFormat format) {
    return {.type = type, .format = format, .is_read = true, .is_integer = true, .count = 1};
}

Shader::ImageBufferDescriptor ImageBuffer(ImageFormat format) {
    return {.format = format, .is_read = true, .is_integer = true, .count = 1};
}

} // Anonymous namespace

TEST_CASE("A declared 1D texture declares Sampled1D without an instruction using it",
          "[shader][spirv][image_capabilities]") {
    for (const TextureType type : {TextureType::Color1D, TextureType::ColorArray1D}) {
        const std::vector<u32> code = Emit({.textures = {Texture(type)}});
        CHECK(CountOpcode(code, spv::Op::OpTypeImage) == 1);
        CHECK(HasCapability(code, spv::Capability::Sampled1D));
    }
    const std::vector<u32> code_2d = Emit({.textures = {Texture(TextureType::Color2D)}});
    CHECK_FALSE(HasCapability(code_2d, spv::Capability::Sampled1D));
}

TEST_CASE("A declared 1D storage image declares Image1D without an instruction using it",
          "[shader][spirv][image_capabilities]") {
    for (const TextureType type : {TextureType::Color1D, TextureType::ColorArray1D}) {
        const std::vector<u32> code = Emit({.images = {Image(type, ImageFormat::R32_UINT)}});
        CHECK(HasCapability(code, spv::Capability::Image1D));
    }
    const std::vector<u32> code_2d =
        Emit({.images = {Image(TextureType::Color2D, ImageFormat::R32_UINT)}});
    CHECK_FALSE(HasCapability(code_2d, spv::Capability::Image1D));
}

TEST_CASE("A typed storage image of an extended format declares StorageImageExtendedFormats",
          "[shader][spirv][image_capabilities]") {
    struct Case {
        ImageFormat format;
        bool extended;
    };
    for (const Case test : {
             Case{ImageFormat::R8_UINT, true},
             Case{ImageFormat::R8_SINT, true},
             Case{ImageFormat::R16_UINT, true},
             Case{ImageFormat::R16_SINT, true},
             Case{ImageFormat::R32G32_UINT, true},
             Case{ImageFormat::R32_UINT, false},
             Case{ImageFormat::R32G32B32A32_UINT, false},
             Case{ImageFormat::Typeless, false},
         }) {
        INFO("format " << static_cast<int>(test.format));
        const std::vector<u32> image = Emit({.images = {Image(TextureType::Color2D, test.format)}});
        CHECK(HasCapability(image, spv::Capability::StorageImageExtendedFormats) == test.extended);
        const std::vector<u32> buffer = Emit({.image_buffers = {ImageBuffer(test.format)}});
        CHECK(HasCapability(buffer, spv::Capability::StorageImageExtendedFormats) == test.extended);
    }
}

TEST_CASE("A storage texel buffer that is only read declares ImageBuffer",
          "[shader][spirv][image_capabilities]") {
    const std::vector<u32> read = Emit({
        .image_buffers = {ImageBuffer(ImageFormat::R32_UINT)},
        .read_image_buffer = true,
    });
    CHECK(CountOpcode(read, spv::Op::OpImageRead) == 1);
    CHECK(HasCapability(read, spv::Capability::ImageBuffer));

    const std::vector<u32> declared = Emit({.image_buffers = {ImageBuffer(ImageFormat::R32_UINT)}});
    CHECK(CountOpcode(declared, spv::Op::OpImageRead) == 0);
    CHECK(HasCapability(declared, spv::Capability::ImageBuffer));

    const std::vector<u32> none = Emit({});
    CHECK_FALSE(HasCapability(none, spv::Capability::ImageBuffer));
}
