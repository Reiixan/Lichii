// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <span>

#include <fmt/format.h>

#include "common/code_module.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/loader.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <link.h>
#endif

namespace Common {
namespace {

[[maybe_unused]] std::string Hex(std::span<const u8> bytes) {
    std::string text;
    for (const u8 byte : bytes) {
        fmt::format_to(std::back_inserter(text), "{:02x}", byte);
    }
    return text;
}

template <typename T>
[[maybe_unused]] T ReadAt(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

#if defined(_WIN32)

std::string BuildId(u64 base) {
    const auto dos = ReadAt<IMAGE_DOS_HEADER>(base);
    const auto headers = ReadAt<IMAGE_NT_HEADERS>(base + static_cast<u64>(dos.e_lfanew));
    const auto& directory = headers.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    for (u32 at = 0; at + sizeof(IMAGE_DEBUG_DIRECTORY) <= directory.Size;
         at += sizeof(IMAGE_DEBUG_DIRECTORY)) {
        const auto entry = ReadAt<IMAGE_DEBUG_DIRECTORY>(base + directory.VirtualAddress + at);
        if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.AddressOfRawData == 0 ||
            entry.SizeOfData < 24) {
            continue;
        }
        const auto record = ReadAt<std::array<u8, 20>>(base + entry.AddressOfRawData);
        if (std::memcmp(record.data(), "RSDS", 4) == 0) {
            std::array<u8, 16> guid;
            std::copy(record.begin() + 4, record.end(), guid.begin());
            // Its first three fields are little-endian numbers.
            std::reverse(guid.begin(), guid.begin() + 4);
            std::reverse(guid.begin() + 4, guid.begin() + 6);
            std::reverse(guid.begin() + 6, guid.begin() + 8);
            return Hex(guid);
        }
    }
    return {};
}

#elif defined(__APPLE__)

std::string BuildId(u64 base) {
    const auto header = ReadAt<mach_header_64>(base);
    u64 at = base + sizeof(header);
    for (u32 i = 0; i < header.ncmds; ++i) {
        const auto command = ReadAt<load_command>(at);
        if (command.cmd == LC_UUID) {
            return Hex(ReadAt<uuid_command>(at).uuid);
        }
        at += command.cmdsize;
    }
    return {};
}

#elif defined(__linux__)

std::string BuildIdNote(u64 begin, u64 end) {
    constexpr u32 BuildIdType = 3;
    const auto padded = [](u32 size) { return (u64{size} + 3) & ~u64{3}; };
    for (u64 at = begin; at + 12 <= end;) {
        const auto [name, size, type] = ReadAt<std::array<u32, 3>>(at);
        const u64 text = at + 12;
        const u64 data = text + padded(name);
        if (data + size > end) {
            break;
        }
        if (type == BuildIdType && name == 4 &&
            ReadAt<std::array<char, 4>>(text) == std::array{'G', 'N', 'U', '\0'}) {
            return Hex({reinterpret_cast<const u8*>(data), size});
        }
        at = data + padded(size);
    }
    return {};
}

std::string BuildId(u64 address) {
    struct Search {
        u64 address;
        std::string id;
    } search{address, {}};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* out) {
            auto& wanted = *static_cast<Search*>(out);
            const std::span headers{info->dlpi_phdr, info->dlpi_phnum};
            const auto holds = [&](const auto& header, u64 at) {
                const u64 begin = info->dlpi_addr + header.p_vaddr;
                return header.p_type == PT_LOAD && at >= begin && at - begin < header.p_memsz;
            };
            if (std::ranges::none_of(headers,
                                     [&](const auto& h) { return holds(h, wanted.address); })) {
                return 0;
            }
            for (const auto& header : headers) {
                const u64 begin = info->dlpi_addr + header.p_vaddr;
                if (header.p_type == PT_NOTE && wanted.id.empty() &&
                    std::ranges::any_of(headers, [&](const auto& h) { return holds(h, begin); })) {
                    wanted.id = BuildIdNote(begin, begin + header.p_memsz);
                }
            }
            return 1;
        },
        &search);
    return search.id;
}

#endif

} // Anonymous namespace

std::optional<CodeModule> CodeModuleAt(u64 address) {
#if defined(_WIN32)
    HMODULE module{};
    char path[MAX_PATH] = "";
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module) ||
        GetModuleFileNameA(module, path, sizeof(path)) == 0) {
        return std::nullopt;
    }
    const char* const slash = std::strrchr(path, '\\');
    const u64 base = reinterpret_cast<u64>(module);
    return CodeModule{slash != nullptr ? slash + 1 : path, base, BuildId(base)};
#elif defined(__APPLE__) || defined(__linux__)
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(address), &info) == 0 || info.dli_fname == nullptr) {
        return std::nullopt;
    }
    const char* const slash = std::strrchr(info.dli_fname, '/');
    const u64 base = reinterpret_cast<u64>(info.dli_fbase);
#ifdef __APPLE__
    std::string id = BuildId(base);
#else
    std::string id = BuildId(address);
#endif
    return CodeModule{slash != nullptr ? slash + 1 : info.dli_fname, base, std::move(id)};
#else
    return std::nullopt;
#endif
}

std::optional<CodeModule> MainCodeModule() {
    return CodeModuleAt(reinterpret_cast<u64>(&MainCodeModule));
}

} // namespace Common
