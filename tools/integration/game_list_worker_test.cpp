// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A cold scan adds each game's row, and its path for HOME, as soon as it is read, and says the
// content provider is complete before the last row, so a game can start while the rest are read.

#include <array>
#include <cstring>
#include <iostream>
#include <memory>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>

#include <fmt/format.h>
#include <zstd.h>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "frontend_common/play_time_manager.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"
#include "qt_common/game_list/model.h"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif

namespace {

using namespace FileSys;
using Files = std::vector<std::pair<std::string, std::vector<u8>>>;

void Check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        std::cerr << "Game-list worker regression failed at line " << location.line() << '\n';
        std::exit(1);
    }
}

template <typename T>
void Put(std::vector<u8>& out, std::size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

std::vector<u8> MakePfs0(const Files& files) {
    std::string strtab;
    for (const auto& file : files) {
        strtab += file.first;
        strtab += '\0';
    }
    std::vector<u8> out;
    Put(out, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(out, 4, static_cast<u32>(files.size()));
    Put(out, 8, static_cast<u32>(strtab.size()));
    out.resize(0x10 + files.size() * 0x18);
    u64 offset = 0;
    u32 name = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x10 + i * 0x18 + 8, static_cast<u64>(files[i].second.size()));
        Put(out, 0x10 + i * 0x18 + 0x10, name);
        offset += files[i].second.size();
        name += static_cast<u32>(files[i].first.size() + 1);
    }
    out.insert(out.end(), strtab.begin(), strtab.end());
    for (const auto& file : files) {
        out.insert(out.end(), file.second.begin(), file.second.end());
    }
    return out;
}

// A decrypted NCA, which opens without keys, with one PartitionFs section.
std::vector<u8> MakeNca(u64 title_id, NcaHeader::ContentType type, const std::vector<u8>& pfs) {
    std::vector<u8> bytes(0xC00);
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = title_id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((pfs.size() + 0x1FF) / 0x200);
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    Put(bytes, 0, header);
    Put(bytes, sizeof(header), fs);
    bytes.insert(bytes.end(), pfs.begin(), pfs.end());
    bytes.resize(std::size_t{header.fs_info[0].end_sector} * 0x200);
    return bytes;
}

// The NCA as a solid NCZ: the header as is, then one zstd frame of the rest.
std::vector<u8> MakeSolidNcz(const std::vector<u8>& nca) {
    constexpr std::size_t Header = 0x4000;
    std::vector<u8> out(nca.begin(), nca.begin() + Header);
    const std::array<u8, 8> magic{'N', 'C', 'Z', 'S', 'E', 'C', 'T', 'N'};
    out.insert(out.end(), magic.begin(), magic.end());
    Put(out, out.size(), u64{1});
    Put(out, out.size(), u64{Header});
    Put(out, out.size(), static_cast<u64>(nca.size() - Header));
    Put(out, out.size(), u64{1});
    out.resize(out.size() + 0x28);
    std::vector<u8> frame(ZSTD_compressBound(nca.size() - Header));
    const auto size =
        ZSTD_compress(frame.data(), frame.size(), nca.data() + Header, nca.size() - Header, 3);
    Check(!ZSTD_isError(size));
    out.insert(out.end(), frame.begin(), frame.begin() + size);
    return out;
}

std::vector<u8> MakeGame(u64 title_id, u8 id, bool solid) {
    CNMTHeader header{};
    header.title_id = title_id;
    header.type = TitleType::Application;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 1;
    ContentRecord record{};
    record.nca_id.fill(id);
    record.type = ContentRecordType::Program;
    const CNMT cnmt{header, {}, {record}, {}};
    std::vector<u8> main(0x8000);
    for (std::size_t i = 0; i < main.size(); ++i) {
        main[i] = static_cast<u8>(i * 31 + id);
    }
    const auto program = MakeNca(title_id, NcaHeader::ContentType::Program,
                                 MakePfs0({{"main", main}, {"main.npdm", std::vector<u8>(0x400, 1)}}));
    const std::string program_name = fmt::format("{:02x}", id);
    std::string program_file;
    for (int i = 0; i < 16; ++i) {
        program_file += program_name;
    }
    return MakePfs0({
        {"meta.cnmt.nca", MakeNca(title_id, NcaHeader::ContentType::Meta,
                                  MakePfs0({{"title.cnmt", cnmt.Serialize()}}))},
        {program_file + (solid ? ".ncz" : ".nca"), solid ? MakeSolidNcz(program) : program},
    });
}

int CountGames(const QStandardItem* parent) {
    int games = 0;
    for (int row = 0; row < parent->rowCount(); ++row) {
        const auto* item = parent->child(row);
        if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
            GameListItemType::Game) {
            ++games;
        } else if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
                   GameListItemType::CustomDir) {
            games += CountGames(item);
        }
    }
    return games;
}

void WriteBytes(const QString& path, const std::vector<u8>& bytes) {
    QFile file{path};
    Check(file.open(QIODevice::WriteOnly));
    Check(file.write(reinterpret_cast<const char*>(bytes.data()), qint64(bytes.size())) ==
          qint64(bytes.size()));
}

void CheckNonBootableNcaFoldersHidden(const QString& root) {
    const QString library = root + QStringLiteral("/nca_folders");
    const QString updates_dir = library + QStringLiteral("/switch1_updates");
    const QString dlc_dir = library + QStringLiteral("/switch1_dlc");
    const QString fw_dir = library + QStringLiteral("/firmware");
    const QString base_dir = library + QStringLiteral("/standalone_base");
    for (const auto& dir : {updates_dir, dlc_dir, fw_dir, base_dir}) {
        Check(QDir{}.mkpath(dir));
    }

    constexpr u64 Base = 0x0100152000022000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    constexpr u64 SysModule = 0x0100000000000001ULL;
    constexpr u64 QLaunch = 0x0100000000001000ULL;

    const auto exefs = MakePfs0({{"main", std::vector<u8>(0x200, 1)},
                                 {"main.npdm", std::vector<u8>(0x400, 1)}});
    const auto data_pfs = MakePfs0({{"data.bin", std::vector<u8>(0x100, 2)}});

    // Switch 1 exe-only update Program NCA (no BKTR section) + BKTR update + Meta + Control.
    WriteBytes(updates_dir + QStringLiteral("/exe_update.nca"),
               MakeNca(Update, NcaHeader::ContentType::Program, exefs));
    auto bktr = MakeNca(Update, NcaHeader::ContentType::Program, exefs);
    NcaFsHeader fs{};
    std::memcpy(&fs, bktr.data() + sizeof(NcaHeader), sizeof(fs));
    fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    Put(bktr, sizeof(NcaHeader), fs);
    WriteBytes(updates_dir + QStringLiteral("/bktr_update.nca"), bktr);
    WriteBytes(updates_dir + QStringLiteral("/update.cnmt.nca"),
               MakeNca(Update, NcaHeader::ContentType::Meta, data_pfs));
    WriteBytes(updates_dir + QStringLiteral("/control.nca"),
               MakeNca(Base, NcaHeader::ContentType::Control, data_pfs));

    // Switch 1 DLC PublicData + Data + Meta + Manual NCAs.
    WriteBytes(dlc_dir + QStringLiteral("/dlc_public.nca"),
               MakeNca(Dlc, NcaHeader::ContentType::PublicData, data_pfs));
    WriteBytes(dlc_dir + QStringLiteral("/dlc_data.nca"),
               MakeNca(Dlc, NcaHeader::ContentType::Data, data_pfs));
    WriteBytes(dlc_dir + QStringLiteral("/dlc.cnmt.nca"),
               MakeNca(Dlc, NcaHeader::ContentType::Meta, data_pfs));
    WriteBytes(dlc_dir + QStringLiteral("/manual.nca"),
               MakeNca(Base, NcaHeader::ContentType::Manual, data_pfs));

    // Firmware system program NCAs + Program NCA without ExeFS + corrupt NCA.
    WriteBytes(fw_dir + QStringLiteral("/sysmodule.nca"),
               MakeNca(SysModule, NcaHeader::ContentType::Program, exefs));
    WriteBytes(fw_dir + QStringLiteral("/qlaunch.nca"),
               MakeNca(QLaunch, NcaHeader::ContentType::Program, exefs));
    WriteBytes(fw_dir + QStringLiteral("/no_exefs.nca"),
               MakeNca(Base, NcaHeader::ContentType::Program, data_pfs));
    WriteBytes(fw_dir + QStringLiteral("/corrupt.nca"), std::vector<u8>(0xC00, 0xA5));

    // One valid standalone base Application Program NCA.
    WriteBytes(base_dir + QStringLiteral("/valid_base_game.nca"),
               MakeNca(Base, NcaHeader::ContentType::Program, exefs));

    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};

    QEventLoop loop;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, &loop, &QEventLoop::quit);
    QTimer::singleShot(60000, &loop, [&loop] { loop.exit(1); });
    QVector<UISettings::GameDir> dirs{{.path = library.toStdString(), .deep_scan = true}};
    model.PopulateAsync(dirs);
    Check(loop.exec() == 0);

    // Only the single valid standalone base Application Program NCA should be listed.
    Check(CountGames(model.invisibleRootItem()) == 1);
    const QStandardItem* folder = nullptr;
    for (int row = 0; row < model.invisibleRootItem()->rowCount(); ++row) {
        const auto* item = model.invisibleRootItem()->child(row);
        if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
            GameListItemType::CustomDir) {
            folder = item;
            break;
        }
    }
    Check(folder != nullptr && folder->rowCount() == 1);
    const auto* game = folder->child(0);
    Check(game != nullptr);
    Check(game->data(GameListItemPath::ProgramIdRole).toULongLong() == Base);
    Check(game->data(GameListItemPath::TitleRole).toString() == QStringLiteral("valid_base_game"));

    // Non-base NCAs must not be registered as Application entries in ManualContentProvider.
    Check(provider.HasEntry(Base, ContentRecordType::Program));
    Check(!provider.HasEntry(Update, ContentRecordType::Program));
    Check(!provider.HasEntry(SysModule, ContentRecordType::Program));
    Check(!provider.HasEntry(QLaunch, ContentRecordType::Program));
}

} // namespace

int main(int argc, char** argv) {
    QTemporaryDir root;
    Check(root.isValid());
    for (const char* variable : {"XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME",
                                 "EDEN_APPDATA_ROAMING"}) {
        qputenv(variable, QDir::toNativeSeparators(root.path()).toLocal8Bit());
    }
    QApplication app{argc, argv};

    const QString games = root.path() + QStringLiteral("/games");
    Check(QDir{}.mkpath(games));
    constexpr int GameCount = 3;
    for (int i = 0; i < GameCount; ++i) {
        const bool solid = i != 0;
        const u64 title_id = 0x0100000000010000ULL + (static_cast<u64>(i) << 16);
        QFile file{games + QStringLiteral("/game%1.%2")
                                .arg(i)
                                .arg(solid ? QStringLiteral("nsz") : QStringLiteral("nsp"))};
        Check(file.open(QIODevice::WriteOnly));
        const auto bytes = MakeGame(title_id, static_cast<u8>(0x11 * (i + 1)), solid);
        Check(file.write(reinterpret_cast<const char*>(bytes.data()), qint64(bytes.size())) ==
              qint64(bytes.size()));
    }

    UISettings::values.cache_game_list.SetValue(false);
    Settings::values.ext_content_from_game_dirs.SetValue(true);
    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};

    struct Batch {
        int games;
        std::size_t application_paths;
        bool content_ready;
        bool scanning;
    };
    std::vector<Batch> batches;
    bool rows_ready_while_scanning = false;
    QObject::connect(&model, &GameListModel::RowsAdded, [&] {
        batches.push_back({CountGames(model.invisibleRootItem()),
                           provider.ListApplicationFiles().size(), model.IsContentReady(),
                           model.IsVerifying()});
    });
    QObject::connect(&model, &GameListModel::RowsReady, [&] {
        rows_ready_while_scanning |= model.IsVerifying();
    });
    QEventLoop loop;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, &loop, &QEventLoop::quit);
    QTimer::singleShot(60000, &loop, [&loop] { loop.exit(1); });
    QVector<UISettings::GameDir> dirs{{.path = games.toStdString(), .deep_scan = false}};
    model.PopulateAsync(dirs);
    Check(loop.exec() == 0);

    Check(CountGames(model.invisibleRootItem()) == GameCount);
    // One batch per game, each before the scan ended, the first with only its own game.
    Check(batches.size() == GameCount);
    for (std::size_t i = 0; i < batches.size(); ++i) {
        Check(batches[i].games == static_cast<int>(i) + 1);
        // A game started now stops the scan, so the rows shown already have their paths.
        Check(batches[i].application_paths == i + 1);
        Check(batches[i].content_ready);
        Check(batches[i].scanning);
    }
    // The view was shown before the first row instead of after the last.
    Check(rows_ready_while_scanning);

    CheckNonBootableNcaFoldersHidden(root.path());
    return 0;
}
