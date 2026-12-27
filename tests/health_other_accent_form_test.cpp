// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on a OneLibrary entry a Mac wrote with an accent stored as
// the Mac lists it, while the stick stores it as one letter (#501): the file
// is there, so the entry is not listed as missing and cannot be deleted as
// one. With no such file it is missing, as any other. Staged and saved, the
// entry has the name as the stick stores it.

// Before sqlite3.h, whose macros have the names of its constants.
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"

#include "engine_change_fixture.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"

#include <QAbstractItemModel>
#include <QGuiApplication>
#include <QSignalSpy>
#include <QTest>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using seabass::gui::LibraryConsistencyController;
using seabass::gui::LibraryConsistencyIssueListModel;
namespace fs = std::filesystem;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failed += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

void write(const fs::path &file)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << "audio";
}

const std::string Listed = "Bjo\xcc\x88rk/Plain/Jo\xcc\x81ga.mp3";
const std::string Stored = "Bj\xc3\xb6rk/Plain/J\xc3\xb3ga.mp3";
const std::string HalfStored = "Bjo\xcc\x88rk/Plain/J\xc3\xb3ga.mp3";

// The forms themselves, below a folder that is no part of the question.
void theForms(const fs::path &scratch)
{
    using seabass::pathFromUtf8;
    using seabass::pathToUtf8;
    const auto formsOf = [&](const fs::path &root, const std::string &file) {
        seabass::infrastructure::paths::FolderNames folders;
        return seabass::infrastructure::paths::otherAccentForms(pathToUtf8(root / pathFromUtf8(file)), pathToUtf8(root),
                                                                folders);
    };
    const fs::path one = scratch / pathFromUtf8("Me\xcc\x81" "dia");
    write(one / pathFromUtf8(Stored));
    write(one / "Plain" / "Joga.mp3");
    auto forms = formsOf(one, Listed);
    check(!forms.cannotTell && forms.files.size() == 1 && forms.files.front() == pathToUtf8(one / pathFromUtf8(Stored)),
          "the file under the stored name, folder and all");
    check(formsOf(one, Stored).files.empty(), "a file is no other form of itself");
#if !defined(__APPLE__)
    // On a Mac the disk opens it as it is, and nobody asks.
    check(formsOf(one, "BJ\xc3\x96RK/Plain/J\xc3\x93GA.mp3").files
              == std::vector<std::string>{pathToUtf8(one / pathFromUtf8(Stored))},
          "a capital of an accented letter is another way to write it");
#endif
    check(formsOf(one, "Plain/Jo\xcc\x81ga.mp3").files.empty(), "a name without the accent is another name");
    check(formsOf(one, "Nowhere/Jo\xcc\x81ga.mp3").files.empty() && !formsOf(one, "Nowhere/Jo\xcc\x81ga.mp3").cannotTell,
          "a folder that is not there holds nothing");
#if !defined(__APPLE__)
    write(one / pathFromUtf8(HalfStored));
    check(formsOf(one, Listed).files.size() == 2, "both of two are named");
#endif
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_other_accent_form");
    const std::string pioneer = seabass::pathToUtf8(stick.pioneer);

    // One OneLibrary entry as a Mac wrote it.
    const std::string listed = seabass::pathToUtf8(stick.root / "Contents" / seabass::pathFromUtf8(Listed));
    {
        const auto rows = seabass::infrastructure::onelibrary::OneLibraryReader(pioneer).readAll();
        require(!rows.empty(), "the fixture's OneLibrary has tracks");
        seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer);
        require(writer.setTrackPath(rows.front().filePath, listed) == 1, "one entry is spelled as a Mac lists it");
        writer.finishWriting();
    }

    LibraryConsistencyController health;
    const auto scan = [&] {
        health.scan(stick.pioneerPath(), {}, {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };
    const auto rowOf = [&](const std::string &path) {
        const auto *rows = health.property("issues").value<QAbstractItemModel *>();
        for (int i = 0; i < rows->rowCount(); ++i) {
            for (const auto &track : rows->index(i, 0).data(LibraryConsistencyIssueListModel::BrokenTracksRole).toList()) {
                if (track.toMap().value(QStringLiteral("filePath")).toString() == QString::fromStdString(path)) {
                    return i;
                }
            }
        }
        return -1;
    };

    scan();
    require(rowOf(listed) >= 0, "with no file of that name the entry is listed as missing");
    check(health.otherAccentForm().isEmpty(), "and as nothing else");
    const int before = health.property("issues").value<QAbstractItemModel *>()->rowCount();

    write(stick.root / "Contents" / seabass::pathFromUtf8(Stored));
    scan();
    const int after = health.property("issues").value<QAbstractItemModel *>()->rowCount();
    check(rowOf(listed) < 0 && after == before - 1,
          "with the file there under the stored name it is not: " + std::to_string(before) + " before, "
              + std::to_string(after) + " after");
#if !defined(__APPLE__)
    // A Mac opens the file by either form and has nothing to say.
    check(health.otherAccentForm() == QStringList{QString::fromStdString(listed)}, "the entry is named as spelled otherwise");
#endif

    fs::remove(stick.root / "Contents" / seabass::pathFromUtf8(Stored));
    scan();
    check(rowOf(listed) >= 0 && health.otherAccentForm().isEmpty(), "a new scan starts over");

    // A file this Mac lists and cannot open, or cannot tell from another
    // (#477): named with why, its entry neither missing nor to be repaired.
    // With the file missing to every look, and with one there.
    using seabass::infrastructure::NameTrouble;
    for (const NameTrouble trouble : {NameTrouble::Unopenable, NameTrouble::Twins}) {
        const bool twins = trouble == NameTrouble::Twins;
        const std::string what = twins ? "one of two names a Mac takes for one: " : "a file a Mac cannot open: ";
        if (twins) {
            write(stick.root / "Contents" / seabass::pathFromUtf8(Listed));
        }
        seabass::infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return seabass::pathToUtf8(path) == listed ? seabass::infrastructure::nameTroubleCode(trouble) : std::error_code();
        };
        scan();
        seabass::infrastructure::doubtAboutNameForTesting = nullptr;
        const QStringList named = health.property("namesInDoubt").toStringList();
        check(rowOf(listed) < 0 && health.property("issues").value<QAbstractItemModel *>()->rowCount() == before - 1,
              what + "its entry is not listed as missing");
        check(named.size() == 1 && named.value(0).startsWith(QString::fromStdString(listed) + QStringLiteral(": "))
                  && named.value(0).contains(twins ? QStringLiteral("cannot tell them apart") : QStringLiteral("cannot open it")),
              what + "named, with why: " + named.join(QStringLiteral("; ")).toStdString());
        check(health.otherAccentForm().isEmpty() && health.uncheckedFiles().isEmpty(), what + "and as nothing else");
    }
    fs::remove(stick.root / "Contents" / seabass::pathFromUtf8(Listed));
    scan();
    check(rowOf(listed) >= 0 && health.property("namesInDoubt").toStringList().isEmpty(), "a new scan starts over again");

#if !defined(__APPLE__)
    {
        auto *registry = seabass::gui::EditSessionRegistry::instance();
        auto *session = registry->openSession(registry->libraryIdForPath(stick.pioneerPath()), QStringLiteral("STICK"),
                                              stick.pioneerPath(), stick.enginePath());
        require(session != nullptr, "the stick's edit session");
        const std::string stored = seabass::pathToUtf8(stick.root / "Contents" / seabass::pathFromUtf8(Stored));
        write(stick.root / "Contents" / seabass::pathFromUtf8(Stored));
        scan();
        const auto names = health.accentNames();
        require(names.size() == 1, "one name is listed");
        const QVariantMap name = names.front().toMap();
        check(name.value(QStringLiteral("oneToConfirm")).toBool() && health.accentNameOfferedCount() == 1
                  && name.value(QStringLiteral("file")).toString() == QString::fromStdString(stored),
              "of another size than the entry's, so a person confirms it");
        health.putAllAccentsRight();
        check(health.accentNameStagedCount() == 0, "Fix All leaves it");
        const QString path = name.value(QStringLiteral("expectedPath")).toString();
        health.putAccentRight(path);
        check(health.accentNameStagedCount() == 1, "staged: " + health.errorMessage().toStdString());
        health.unstageAccentName(path);
        check(health.accentNameStagedCount() == 0 && !session->hasChange(seabass::gui::RespellAccentsChange::changeId()),
              "unstaged, nothing is left to save");
        health.putAccentRight(path);
        QSignalSpy saved(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->save();
        require(QTest::qWaitFor([&] { return !saved.isEmpty(); }, seabass::tests::HangLimitMs), "the save ends");
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the check runs again");
        QCoreApplication::processEvents();
        check(health.accentNames().isEmpty() && health.otherAccentForm().isEmpty() && health.accentNameStagedCount() == 0,
              "after the save there is no such name");
        bool right = false;
        for (const auto &row : seabass::infrastructure::onelibrary::OneLibraryReader(pioneer).readAll()) {
            right = right || row.filePath == stored;
        }
        check(right, "OneLibrary has the name as the stick stores it");
    }
#endif

    theForms(stick.root / "forms");
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
