// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <optional>
#include <utility>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <archive.h>
#include <archive_entry.h>
#include <quazip.h>
#include <quazipfile.h>

#include "lichii/mod_store/mod_store_install.h"

using namespace ModStore;
using namespace Qt::StringLiterals;

namespace {

const QString Title = u"0100A1B2C3D4E000"_s;

struct Member {
    QString path;
    QByteArray bytes;
};

QByteArray Digest(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

QString WriteZip(const QDir& dir, const QString& name, const QList<Member>& members,
                 std::optional<uint> os_code = {}) {
    const QString path = dir.filePath(name);
    QuaZip zip(path);
    if (os_code) {
        zip.setOsCode(*os_code);
    }
    if (!zip.open(QuaZip::mdCreate)) {
        return {};
    }
    for (const auto& member : members) {
        QuaZipFile file(&zip);
        QuaZipNewInfo info(member.path);
        info.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        if (!file.open(QIODevice::WriteOnly, info) ||
            file.write(member.bytes) != member.bytes.size()) {
            return {};
        }
        file.close();
    }
    zip.close();
    return zip.getZipError() == 0 ? path : QString{};
}

QString Write7z(const QDir& dir, const QString& name, const QList<Member>& members,
                const QString& link = {}) {
    const QString path = dir.filePath(name);
    archive* writer = archive_write_new();
    archive_write_set_format_7zip(writer);
    archive_write_set_format_option(writer, "7zip", "compression", "lzma2");
    bool ok =
        archive_write_open_filename(writer, QFile::encodeName(path).constData()) == ARCHIVE_OK;
    for (const auto& member : members) {
        archive_entry* entry = archive_entry_new();
        archive_entry_set_pathname_utf8(entry, member.path.toUtf8().constData());
        archive_entry_set_filetype(entry, AE_IFREG);
        archive_entry_set_perm(entry, 0644);
        archive_entry_set_size(entry, member.bytes.size());
        ok = ok && archive_write_header(writer, entry) == ARCHIVE_OK &&
             archive_write_data(writer, member.bytes.constData(), member.bytes.size()) ==
                 member.bytes.size();
        archive_entry_free(entry);
    }
    if (!link.isEmpty()) {
        archive_entry* entry = archive_entry_new();
        archive_entry_set_pathname_utf8(entry, link.toUtf8().constData());
        archive_entry_set_filetype(entry, AE_IFLNK);
        archive_entry_set_symlink_utf8(entry, "../../outside");
        ok = ok && archive_write_header(writer, entry) == ARCHIVE_OK;
        archive_entry_free(entry);
    }
    ok = archive_write_close(writer) == ARCHIVE_OK && ok;
    archive_write_free(writer);
    return ok ? path : QString{};
}

} // namespace

class ModStoreInstallTest : public QObject {
    Q_OBJECT

private:
    QTemporaryDir temp;
    QString root;

    InstallResult Install(const QString& archive, const QString& id, bool external = true,
                          const QStringList& components = {}) {
        InstallDetails details{.author = u"Fixture"_s,
                               .source = external ? Source::GameBanana : Source::Submission,
                               .components = components};
        return InstallMod(root, Title, id, u"Fixture mod"_s, u"1-0011223344556677"_s, archive,
                          Digest(archive), external, details);
    }

    QString Installed(const QString& id, const QString& path) const {
        QFile file(QDir(root).filePath(Title + u'/' + id + u'/' + path));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString{};
    }

    bool Exists(const QString& id, const QString& path = {}) const {
        return QFileInfo::exists(QDir(root).filePath(Title + u'/' + id + u'/' + path));
    }

private slots:
    void init() {
        QVERIFY(temp.isValid());
        root = temp.filePath(u"load-%1"_s.arg(QTest::currentTestFunction()));
    }

    void installsWrappedZip() {
        const auto zip = WriteZip(temp.path(), u"wrapped.zip"_s,
                                  {{u"My Mod v2/romfs/Data/a.txt"_s, "alpha"},
                                   {u"My Mod v2/README.txt"_s, "readme"},
                                   {u"My Mod v2/preview.png"_s, "png"}});
        const auto result = Install(zip, u"gb-1"_s);
        QCOMPARE(result.error, QString{});
        QVERIFY(result.choices.isEmpty());
        QCOMPARE(Installed(u"gb-1"_s, u"romfs/Data/a.txt"_s), u"alpha"_s);
        QCOMPARE(Installed(u"gb-1"_s, u"README.txt"_s), u"readme"_s);
        QVERIFY(!Exists(u"gb-1"_s, u"preview.png"_s));
    }

    void skipsMacMetadataAndKeepsTildeFolders() {
        const auto zip = WriteZip(temp.path(), u"mac.zip"_s,
                                  {{u"Mod/romfs/Paks/~mods/a_P.pak"_s, "pak"},
                                   {u"Mod/romfs/Paks/~mods/._a_P.pak"_s, "fork"},
                                   {u"Mod/romfs/.DS_Store"_s, "ds"},
                                   {u"__MACOSX/Mod/romfs/Paks/~mods/._a_P.pak"_s, "fork"}});
        const auto result = Install(zip, u"gb-8"_s);
        QCOMPARE(result.error, QString{});
        QVERIFY(result.choices.isEmpty());
        QCOMPARE(Installed(u"gb-8"_s, u"romfs/Paks/~mods/a_P.pak"_s), u"pak"_s);
        QVERIFY(!Exists(u"gb-8"_s, u"romfs/Paks/~mods/._a_P.pak"_s));
        QVERIFY(!Exists(u"gb-8"_s, u"romfs/.DS_Store"_s));

        const auto short_name =
            WriteZip(temp.path(), u"short.zip"_s, {{u"Mod/romfs/PROGRA~1/a.txt"_s, "a"}});
        QVERIFY(!Install(short_name, u"gb-9"_s).error.isEmpty());
    }

    void acceptsWindowsSeparators() {
        const auto zip = WriteZip(
            temp.path(), u"windows.zip"_s,
            {{u"Mod\\romfs\\Model\\a.bfres"_s, "model"}, {u"Mod\\README.md"_s, "readme"}}, 0);
        const auto result = Install(zip, u"gb-11"_s);
        QCOMPARE(result.error, QString{});
        QCOMPARE(Installed(u"gb-11"_s, u"romfs/Model/a.bfres"_s), u"model"_s);
        QCOMPARE(Installed(u"gb-11"_s, u"README.md"_s), u"readme"_s);
    }

    void offersAndInstallsChosenComponents() {
        const auto zip = WriteZip(temp.path(), u"bundle.zip"_s,
                                  {{u"12-5/exefs/aspect.pchtxt"_s, "aspect"},
                                   {u"HUD/exefs/hud.pchtxt"_s, "hud"},
                                   {u"README.txt"_s, "readme"}});
        auto result = Install(zip, u"gb-2"_s);
        QCOMPARE(result.error, QString{});
        QCOMPARE(result.choices.size(), 2);
        QCOMPARE(result.choices[0].key, u"12-5"_s);
        QCOMPARE(result.choices[1].name, u"HUD"_s);
        QCOMPARE(result.choices[1].folders, QStringList{u"exefs"_s});
        QVERIFY(result.choices[0].conflicts.isEmpty());
        QVERIFY(!Exists(u"gb-2"_s));

        result = Install(zip, u"gb-2"_s, true, {u"12-5"_s, u"HUD"_s});
        QCOMPARE(result.error, QString{});
        QCOMPARE(Installed(u"gb-2"_s, u"exefs/aspect.pchtxt"_s), u"aspect"_s);
        QCOMPARE(Installed(u"gb-2"_s, u"exefs/hud.pchtxt"_s), u"hud"_s);
        const auto mods = ReadInstalledMods(root, Title);
        QCOMPARE(mods.size(), 1);
        QCOMPARE(mods.front().components, (QStringList{u"12-5"_s, u"HUD"_s}));

        result = Install(zip, u"gb-2"_s, true, {u"Missing"_s});
        QVERIFY(!result.error.isEmpty());
        QCOMPARE(Installed(u"gb-2"_s, u"exefs/hud.pchtxt"_s), u"hud"_s);
    }

    void keepsRootComponentChoice() {
        const auto zip =
            WriteZip(temp.path(), u"rooted.zip"_s,
                     {{u"romfs/base.bin"_s, "base"}, {u"Optional/romfs/extra.bin"_s, "extra"}});
        auto result = Install(zip, u"gb-10"_s);
        QCOMPARE(result.choices.size(), 2);
        QVERIFY(std::ranges::any_of(result.choices, [](const ModComponent& choice) {
            return choice.key.isEmpty() && choice.name == u"Fixture mod"_s;
        }));
        result = Install(zip, u"gb-10"_s, true, {QString{}});
        QCOMPARE(result.error, QString{});
        QCOMPARE(Installed(u"gb-10"_s, u"romfs/base.bin"_s), u"base"_s);
        QVERIFY(!Exists(u"gb-10"_s, u"romfs/extra.bin"_s));
        const auto mods = ReadInstalledMods(root, Title);
        QCOMPARE(mods.size(), 1);
        QCOMPARE(mods.front().components, QStringList{QString{}});
    }

    void rejectsConflictingComponents() {
        const auto zip = WriteZip(temp.path(), u"alternatives.zip"_s,
                                  {{u"Console/exefs/60fps.pchtxt"_s, "console"},
                                   {u"Emulator/exefs/60fps.pchtxt"_s, "emulator"}});
        const auto result = Install(zip, u"gb-3"_s);
        QCOMPARE(result.choices.size(), 2);
        QCOMPARE(result.choices[0].conflicts, QList<int>{1});
        QCOMPARE(result.choices[1].conflicts, QList<int>{0});
        QVERIFY(!Install(zip, u"gb-3"_s, true, {u"Console"_s, u"Emulator"_s}).error.isEmpty());
        QVERIFY(!Exists(u"gb-3"_s));
        QCOMPARE(Install(zip, u"gb-3"_s, true, {u"Emulator"_s}).error, QString{});
        QCOMPARE(Installed(u"gb-3"_s, u"exefs/60fps.pchtxt"_s), u"emulator"_s);
    }

    void flagsHiddenComponentConflicts() {
        const auto zip = WriteZip(temp.path(), u"hidden.zip"_s,
                                  {{u"A/romfs/README.txt"_s, "a"},
                                   {u"A/romfs/a.bin"_s, "a"},
                                   {u"B/romfs/README.txt"_s, "b"},
                                   {u"B/romfs/b.bin"_s, "b"},
                                   {u"C/romfs/F"_s, "file"},
                                   {u"D/romfs/F/x"_s, "nested"}});
        const auto result = Install(zip, u"gb-12"_s);
        QCOMPARE(result.choices.size(), 4);
        QCOMPARE(result.choices[0].conflicts, QList<int>{1});
        QCOMPARE(result.choices[1].conflicts, QList<int>{0});
        QCOMPARE(result.choices[2].conflicts, QList<int>{3});
        QCOMPARE(result.choices[3].conflicts, QList<int>{2});
        QVERIFY(!Install(zip, u"gb-12"_s, true, {u"C"_s, u"D"_s}).error.isEmpty());
        QVERIFY(!Exists(u"gb-12"_s));
        QCOMPARE(Install(zip, u"gb-12"_s, true, {u"A"_s, u"C"_s}).error, QString{});
    }

    void installs7zWithTitleFolder() {
        const auto archive =
            Write7z(temp.path(), u"titled.7z"_s,
                    {{u"Pack/atmosphere/contents/%1/romfs/x.bin"_s.arg(Title.toLower()), "seven"},
                     {u"Pack/notes.txt"_s, "ignored"}});
        QVERIFY(!archive.isEmpty());
        QCOMPARE(Install(archive, u"gb-4"_s).error, QString{});
        QCOMPARE(Installed(u"gb-4"_s, u"romfs/x.bin"_s), u"seven"_s);

        const auto other = Write7z(temp.path(), u"other.7z"_s,
                                   {{u"0100000000010000/romfs/x.bin"_s, "other title"}});
        QVERIFY(!Install(other, u"gb-5"_s).error.isEmpty());
        QVERIFY(!Exists(u"gb-5"_s));
    }

    void rejectsUnsafe7z() {
        const auto traversal =
            Write7z(temp.path(), u"traversal.7z"_s, {{u"../evil/romfs/x.bin"_s, "evil"}});
        QVERIFY(!traversal.isEmpty());
        QVERIFY(!Install(traversal, u"gb-6"_s).error.isEmpty());
        const auto link =
            Write7z(temp.path(), u"link.7z"_s, {{u"Mod/romfs/x.bin"_s, "x"}}, u"Mod/romfs/link"_s);
        QVERIFY(!link.isEmpty());
        QVERIFY(!Install(link, u"gb-6"_s).error.isEmpty());
        QVERIFY(!Exists(u"gb-6"_s));
        QVERIFY(QFileInfo(temp.filePath(u"evil"_s)).exists() == false);
    }

    void installsRar() {
        const QString archive = QStringLiteral(MOD_STORE_FIXTURES "/plain.rar");
        QCOMPARE(Install(archive, u"gb-7"_s).error, QString{});
        QCOMPARE(Installed(u"gb-7"_s, u"romfs/Data/marker.txt"_s), u"inert test payload\n"_s);
    }

    void rejectsEncryptedRar() {
        const QString archive = QStringLiteral(MOD_STORE_FIXTURES "/locked.rar");
        const auto result = Install(archive, u"gb-8"_s);
        QVERIFY(result.error.contains(u"password"_s));
        QVERIFY(!Exists(u"gb-8"_s));
    }

    void keepsHostedPackagesStrict() {
        const auto loose =
            WriteZip(temp.path(), u"loose.zip"_s, {{u"romfs/a.txt"_s, "a"}, {u"extra.bin"_s, "x"}});
        QVERIFY(!Install(loose, u"hosted"_s, false).error.isEmpty());
        const auto seven = Write7z(temp.path(), u"hosted.7z"_s, {{u"romfs/a.txt"_s, "a"}});
        QVERIFY(!Install(seven, u"hosted"_s, false).error.isEmpty());
        const auto clean = WriteZip(temp.path(), u"clean.zip"_s, {{u"romfs/a.txt"_s, "a"}});
        QCOMPARE(Install(clean, u"hosted"_s, false).error, QString{});
        QCOMPARE(Installed(u"hosted"_s, u"romfs/a.txt"_s), u"a"_s);
    }
};

QTEST_GUILESS_MAIN(ModStoreInstallTest)
#include "mod_store_install.moc"
