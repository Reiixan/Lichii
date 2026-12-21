// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <system_error>
#include <QFile>
#include <quazip.h>
#include <quazipfile.h>
#include <quazipfileinfo.h>
#include <quazipnewinfo.h>
#include "lichii/util/settings_archive.h"

namespace SettingsArchive {

namespace {

constexpr int MaxEntries = 4096;
constexpr qint64 MaxEntrySize = 16 * 1024 * 1024;
constexpr qint64 MaxTotalSize = 128 * 1024 * 1024;

} // namespace

bool Write(const QString& path, const FrontendCommon::SettingsTransfer::Files& entries) {
    // Read takes no more than this.
    qint64 total = 0;
    for (const auto& [name, contents] : entries) {
        total += static_cast<qint64>(contents.size());
        if (static_cast<qint64>(contents.size()) > MaxEntrySize) {
            return false;
        }
    }
    if (entries.size() > static_cast<std::size_t>(MaxEntries) || total > MaxTotalSize) {
        return false;
    }
    const QString partial = path + QStringLiteral(".part");
    QFile::remove(partial);
    {
        QuaZip zip(partial);
        zip.setUtf8Enabled(true);
        if (!zip.open(QuaZip::mdCreate)) {
            return false;
        }
        for (const auto& [name, contents] : entries) {
            QuaZipFile file(&zip);
            QuaZipNewInfo info(QString::fromStdString(name));
            info.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup |
                                QFile::ReadOther);
            if (!file.open(QIODevice::WriteOnly, info) ||
                file.write(contents.data(), static_cast<qint64>(contents.size())) !=
                    static_cast<qint64>(contents.size())) {
                zip.close();
                QFile::remove(partial);
                return false;
            }
            file.close();
            if (file.getZipError() != UNZ_OK) {
                zip.close();
                QFile::remove(partial);
                return false;
            }
        }
        zip.close();
        if (zip.getZipError() != UNZ_OK) {
            QFile::remove(partial);
            return false;
        }
    }
    // Replaces an earlier export in one step, so a failure keeps it.
    std::error_code ec;
    std::filesystem::rename(std::filesystem::path{partial.toStdU16String()},
                            std::filesystem::path{path.toStdU16String()}, ec);
    if (ec) {
        QFile::remove(partial);
        return false;
    }
    return true;
}

std::optional<FrontendCommon::SettingsTransfer::Files> Read(const QString& path) {
    QuaZip zip(path);
    if (!zip.open(QuaZip::mdUnzip) || zip.getEntriesCount() > MaxEntries) {
        return std::nullopt;
    }
    FrontendCommon::SettingsTransfer::Files entries;
    qint64 total = 0;
    for (bool more = zip.goToFirstFile(); more; more = zip.goToNextFile()) {
        QuaZipFileInfo64 info;
        if (!zip.getCurrentFileInfo(&info)) {
            return std::nullopt;
        }
        if (info.name.endsWith(QLatin1Char{'/'})) {
            continue;
        }
        total += static_cast<qint64>(info.uncompressedSize);
        if (static_cast<qint64>(info.uncompressedSize) > MaxEntrySize || total > MaxTotalSize) {
            return std::nullopt;
        }
        QuaZipFile file(&zip);
        if (!file.open(QIODevice::ReadOnly)) {
            return std::nullopt;
        }
        const QByteArray data = file.read(MaxEntrySize + 1);
        // close() clears a read error, so it is checked first.
        const int read_error = file.getZipError();
        file.close();
        if (read_error != UNZ_OK || file.getZipError() != UNZ_OK ||
            static_cast<quint64>(data.size()) != info.uncompressedSize) {
            return std::nullopt;
        }
        entries.emplace(info.name.toStdString(), data.toStdString());
    }
    if (zip.getZipError() != UNZ_OK) {
        return std::nullopt;
    }
    return entries;
}

} // namespace SettingsArchive
