// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"

struct ZSTD_DCtx_s;

namespace FileSys {

struct NupDecompressCache;

/// The largest zstd window a NUP member's frame may ask for: 128 MiB. It is zstd's own default for
/// streaming decoders, which spilled members always used, and as much as any zstd compression
/// level writes (the NUP writer sets only the level). Where zstd would reserve the window (the
/// header probe, spilled members), a frame asking for more is refused rather than given up to
/// 2 GiB. The in-memory decoder writes into the member's own buffer and reserves no window, so
/// there the cap only keeps every NUP decoder alike: zstd still decodes a whole frame that fits
/// in one pass without checking it.
constexpr int NupZstdWindowLogMax = 27;

/// A zstd decoder for NUP members, which refuses a frame whose window is over
/// NupZstdWindowLogMax. Null when it cannot be made; free it with ZSTD_freeDCtx.
[[nodiscard]] ZSTD_DCtx_s* CreateNupZstdDecoder();

/**
 * NUP (NX Package) container: stores loose ExeFS/RomFS trees for a base program,
 * its updates and add-on content in one file. Layout:
 *
 *   Superblock (0x80 bytes, magic "NUP\x01")
 *   Table of Contents (packages, dir/file nodes, children array, string pool)
 *   Blob region (per-file extents, raw or zstd codec, 16-byte aligned)
 *
 * Per-package meta TLVs carry NPDM and NACP bytes, title names (default + localized),
 * icons and a display version. All integers little-endian.
 */
class NupContainer {
public:
    static constexpr std::array<u8, 4> HeaderMagic{'N', 'U', 'P', 0x01};
    static constexpr std::array<std::string_view, 3> EditionProgramPaths{"program1", "program/1",
                                                                         "program/program1"};
    static std::optional<u64> GetEditionProgramId(u64 title_id);
    /// Memory budget for decoded zstd members.
    static constexpr std::size_t DefaultCacheCap = 512 * 1024 * 1024;

    enum class PackageKind : u8 {
        Base = 0,
        Update = 1,
        Addon = 2,
    };

    enum class MetadataLayout { Standard, Shifted, ShiftedWithStandardControl };
    static MetadataLayout DetectMetadataLayout(std::span<const u8> block);
    static u16 MetadataTag(u16 stored, std::span<const u8> value, MetadataLayout layout);

    struct PackageInfo {
        u64 title_id{};
        u32 version{};
        PackageKind kind{};
        bool standalone_update{};
        u32 root_dir{};
        u32 exefs_dir{};
        u32 romfs_dir{};
        u64 meta_offset{};
        u32 meta_size{};

        std::vector<u8> npdm;
        std::vector<u8> nacp;
        std::optional<std::array<u8, 32>> legacy_build_id;
        std::string title_name;
        std::string publisher;
        std::string source_dump;
        std::vector<std::pair<std::string, std::string>> localized_titles;
        std::vector<u8> icon;
        std::vector<std::pair<std::string, std::vector<u8>>> localized_icons;
        std::string display_version;

        std::string DisplayVersion() const;
    };

    struct ProgramSelection {
        std::size_t package_index;
        VirtualDir exefs;
        u64 program_id;
        std::string_view embedded_program_path{};
    };

    /// Quick magic check without a full parse.
    static bool IsNupFile(const VirtualFile& file);

    /// Deletes spill files in `dir` whose owning process ended (and old-format ones over an
    /// hour old). Runs once per process for the default spill directory.
    static void RemoveLeftoverSpills(const std::filesystem::path& dir);
    /// The process ID spill file names start with.
    static u64 CurrentProcessIdForSpills();

    /// Recursively merges overlay into a copy of base; overlay paths win.
    static VirtualDir MergeShadowDirs(const VirtualDir& base, const VirtualDir& overlay);

    /// How many bytes the spilled members of one container of `container_size` bytes may take on
    /// disk in all (each container has its own, even over the same file): SpillBudgetRatio times the container plus SpillBudgetFloor. A member's table
    /// entry gives its decoded size, which a crafted container can make far larger than its
    /// stored bytes (a zstd frame decodes up to 32768 times its size, and members may share one
    /// extent), so without a budget one container could fill the disk.
    static constexpr u64 SpillBudgetRatio = 16;
    static constexpr u64 SpillBudgetFloor = u64{2} << 30;
    [[nodiscard]] static constexpr u64 SpillBudget(u64 container_size) {
        constexpr u64 max = ~u64{0};
        const u64 scaled = container_size > (max - SpillBudgetFloor) / SpillBudgetRatio
                               ? max - SpillBudgetFloor
                               : container_size * SpillBudgetRatio;
        return scaled + SpillBudgetFloor;
    }

    /// What a spilled member leaves free on the spill directory's disk: one that would leave less
    /// fails to read.
    static constexpr u64 SpillFreeSpaceMargin = u64{1} << 30;

    /// The bytes free to the process at a directory, or nothing when it cannot be told (then
    /// only the budget applies). std::filesystem::space by default.
    using FreeSpaceProvider = std::optional<u64> (*)(const std::filesystem::path& dir);
    /// Tests only: replaces the provider for every container; null restores the default.
    static void SetFreeSpaceProviderForTest(FreeSpaceProvider provider);

    /// Zstd members larger than half of `memory_cache_cap` are decompressed to a temporary file
    /// in `spill_dir` (the cache directory by default) instead of being held in memory. Each takes
    /// its decoded size from the container's spill budget when it starts, and one that would go
    /// past it, or leave less than SpillFreeSpaceMargin free on the disk, fails to read.
    explicit NupContainer(VirtualFile file_, std::size_t memory_cache_cap = DefaultCacheCap,
                          std::filesystem::path spill_dir_ = {});
    ~NupContainer();

    Loader::ResultStatus GetStatus() const {
        return status;
    }

    const std::vector<PackageInfo>& GetPackages() const {
        return packages;
    }

    std::optional<std::size_t> FindPackage(PackageKind kind,
                                           std::optional<u64> title_id = std::nullopt) const;
    std::optional<std::size_t> FindBasePackage() const;
    /// Highest version among Update packages, if any.
    std::optional<std::size_t> FindBestUpdatePackage() const;
    std::optional<ProgramSelection> SelectProgram();
    /// Highest version of the selected Switch 2 program's marked upgrade pack, if any.
    std::optional<std::size_t> FindUpgradePack(u64 program_id);

    /// Opens a member file by node index; raw extents are zero-copy views into
    /// the container, zstd extents are decompressed only as far as reads reach,
    /// cached in memory or, when large, in a temporary file.
    VirtualFile OpenFile(std::size_t file_index);

    VirtualDir GetExeFSDir(std::size_t package_index);
    VirtualDir GetRomFSDir(std::size_t package_index);
    VirtualDir GetPackageDir(std::size_t package_index);
    VirtualDir GetPackageSubdirectory(std::size_t package_index, std::string_view path);
    std::optional<u32> FindPackageSubdirectoryIndex(std::size_t package_index,
                                                    std::string_view path) const;

    /// Stream-hashes every member file against its stored SHA-256.
    Loader::ResultStatus VerifyIntegrity(
        std::function<bool(std::size_t, std::size_t)> progress_callback) const;

    std::size_t GetFileCount() const {
        return files.size();
    }

    bool IsZstdMember(std::size_t file_index) const {
        return file_index < files.size() && files[file_index].size != 0 &&
               files[file_index].codec != 0;
    }

private:
    struct DirNode {
        std::string name;
        u32 first_child{};
        u32 child_count{};
    };

    struct FileNode {
        std::string name;
        u64 size{};
        std::array<u8, 0x20> sha256{};
        u64 extent_offset{};
        u64 extent_size{};
        u8 codec{};
    };

    struct ZstdProbeScratch;
    bool Parse();
    bool ParseMeta(PackageInfo& package);
    bool ValidateDirTree() const;
    /// With serve_stand_ins, a .zs member with no zstd header is served from a sound sibling.
    void BuildDirTree(u32 dir_index, VectorVfsDirectory& out, bool serve_stand_ins,
                      ZstdProbeScratch& scratch);
    VirtualFile OpenFileAs(std::size_t file_index, const std::string& name);
    /// Whether a member starts with the zstd frame magic; nothing when it cannot be read.
    std::optional<bool> HasZstdMagic(std::size_t file_index, ZstdProbeScratch& scratch) const;
    /// A sound sibling to serve in place of a damaged .zs member, if any.
    std::optional<std::size_t> FindStandIn(std::size_t damaged,
                                           std::span<const std::size_t> siblings,
                                           ZstdProbeScratch& scratch) const;
    VirtualDir BuildPackageDir(u32 dir_index, bool serve_stand_ins);
    std::vector<u8> ReadExtentRaw(const FileNode& node) const;

    VirtualFile file;
    Loader::ResultStatus status{Loader::ResultStatus::ErrorNullFile};

    u64 toc_offset{};
    u64 toc_size{};
    u64 blob_offset{};
    u64 file_size{};

    std::vector<DirNode> dirs;
    std::vector<FileNode> files;
    std::vector<u32> children;
    std::vector<PackageInfo> packages;

    std::vector<VirtualDir> exefs_dir_cache;
    std::vector<VirtualDir> romfs_dir_cache;

    std::shared_ptr<NupDecompressCache> cache;
};

} // namespace FileSys
