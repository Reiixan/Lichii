// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include "lichii/util/settings_archive.h"

class SettingsArchiveTest : public QObject {
    Q_OBJECT

private slots:
    void RoundTrip() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("settings.lichii-settings"));
        const FrontendCommon::SettingsTransfer::Files entries{
            {"manifest.ini", "[Lichii]\nformat_version=1\n"},
            {"qt-config.ini", std::string(100000, 'a')},
            {"custom/0100152000022000.ini", "[Cpu]\nvalue=1\n"},
            {"input/Pro Controller \xc3\xa9.ini", "[Controls]\n"},
        };
        QVERIFY(SettingsArchive::Write(path, entries));
        QVERIFY(!QFile::exists(path + QStringLiteral(".part")));
        const auto read = SettingsArchive::Read(path);
        QVERIFY(read.has_value());
        QVERIFY(*read == entries);
    }

    void ReplacesEarlierExport() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("settings.lichii-settings"));
        const FrontendCommon::SettingsTransfer::Files first{{"manifest.ini", "[Lichii]\n"}};
        const FrontendCommon::SettingsTransfer::Files second{
            {"manifest.ini", "[Lichii]\nformat_version=1\n"}, {"qt-config.ini", "[UI]\n"}};
        QVERIFY(SettingsArchive::Write(path, first));
        QVERIFY(SettingsArchive::Write(path, second));
        QVERIFY(!QFile::exists(path + QStringLiteral(".part")));
        const auto read = SettingsArchive::Read(path);
        QVERIFY(read.has_value());
        QVERIFY(*read == second);
    }

    void Damaged() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("settings.lichii-settings"));
        std::string text;
        for (int i = 0; i < 20000; ++i) {
            text += "line " + std::to_string(i * 7919 % 10007) + "\n";
        }
        QVERIFY(SettingsArchive::Write(path,
                                       {{"manifest.ini", "[Lichii]\n"}, {"qt-config.ini", text}}));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QByteArray bytes = file.readAll();
        const qsizetype middle = bytes.indexOf("qt-config.ini") + 2000;
        for (qsizetype i = middle; i < middle + 64; ++i) {
            bytes[i] = static_cast<char>(bytes[i] ^ 0x5a);
        }
        file.seek(0);
        file.write(bytes);
        file.close();
        QVERIFY(!SettingsArchive::Read(path).has_value());
    }

    void NotAZip() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("qt-config.ini"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("[Renderer]\nvalue=1\n");
        file.close();
        QVERIFY(!SettingsArchive::Read(path).has_value());
        QVERIFY(!SettingsArchive::Read(dir.filePath(QStringLiteral("missing"))).has_value());
    }
};

QTEST_GUILESS_MAIN(SettingsArchiveTest)
#include "settings_archive.moc"
