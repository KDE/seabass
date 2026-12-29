// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #434: the copy Clean Up keeps is chosen by what the library says of each,
// so one with a higher bitrate in its row could be kept with no file, and the
// copy that plays lost its row and was listed for deletion. On an Engine
// library with one song twice, the second the better one by its row:
//
// - its file missing, or not readable: the group is not offered, which is
//   said, and picking the two by hand is refused.
// - both files there, or neither: offered and saved as before.
// - its file gone between the scan and the save: the save leaves the group.
// - a row's number another song's by the save: the page's save is refused as
//   a whole, the library changed since it was read (#627); the change by
//   itself leaves the group, and says so (#626). Library Health's Repair too.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>
#include <QVariantMap>

#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "gui/cleanup_controller.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::gui::CleanupController;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::pathToQString;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAIL: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

[[noreturn]] void stop(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(1);
}

struct Stick
{
    fs::path root;

    QString engine() const { return pathToQString(root / "Engine Library"); }
    fs::path db() const { return root / "Engine Library" / "Database2" / "m.db"; }
    fs::path kept() const { return root / "folderB" / "Duplicate Song.mp3"; }
    fs::path other() const { return root / "folderA" / "Duplicate Song.mp3"; }

    size_t listed() const
    {
        return seabass::infrastructure::cleanup::PendingDeletionManifest(
                   seabass::pathToUtf8(seabass::infrastructure::paths::stickPendingDeletions(root)))
            .list()
            .size();
    }
    // The rows left, "1 2" when both are.
    std::string rows() const
    {
        sqlite3 *raw = nullptr;
        std::string ids;
        if (sqlite3_open_v2(seabass::pathToUtf8(db()).c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK
            || sqlite3_exec(
                   raw, "SELECT id FROM Track ORDER BY id",
                   [](void *into, int, char **values, char **) {
                       auto &text = *static_cast<std::string *>(into);
                       text += (text.empty() ? "" : " ") + std::string(values[0]);
                       return 0;
                   },
                   &ids, nullptr)
                != SQLITE_OK) {
            stop("could not read the rows");
        }
        sqlite3_close(raw);
        return ids;
    }
};

Stick freshStick(const fs::path &scratch, const fs::path &fixture, const std::string &name, bool keptThere, bool otherThere)
{
    const Stick stick{scratch / name};
    fs::create_directories(stick.db().parent_path());
    fs::create_directories(stick.kept().parent_path());
    fs::create_directories(stick.other().parent_path());
    fs::copy_file(fixture / "Database2" / "m.db", stick.db());
    sqlite3 *raw = nullptr;
    if (sqlite3_open(seabass::pathToUtf8(stick.db()).c_str(), &raw) != SQLITE_OK
        || sqlite3_exec(raw, "UPDATE Track SET bitrate = CASE id WHEN 2 THEN 320 ELSE 128 END", nullptr, nullptr,
                        nullptr) != SQLITE_OK
        || sqlite3_changes(raw) != 2) {
        stop("could not set the bitrates");
    }
    sqlite3_close(raw);
    if (keptThere) {
        std::ofstream(stick.kept(), std::ios::binary) << "audio";
    }
    if (otherThere) {
        std::ofstream(stick.other(), std::ios::binary) << "audio";
    }
    return stick;
}

// The library written anew: the row's number is another song's.
void renumber(const Stick &stick, const std::string &id)
{
    sqlite3 *raw = nullptr;
    const std::string sql = "UPDATE Track SET title = 'Third Song', path = '../folderC/Third Song.mp3' WHERE id = " + id;
    if (sqlite3_open(seabass::pathToUtf8(stick.db()).c_str(), &raw) != SQLITE_OK
        || sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK || sqlite3_changes(raw) != 1) {
        stop("could not renumber the row");
    }
    sqlite3_close(raw);
}

void waitIdle(CleanupController &controller)
{
    if (!QTest::qWaitFor([&] { return !controller.busy(); }, 60000)) {
        stop("the controller never came to rest");
    }
}

void notOffered(const Stick &stick, const std::string &what, const QString &said)
{
    CleanupController controller;
    controller.scan(QStringLiteral("engine"), stick.engine());
    waitIdle(controller);
    check(controller.plansModel()->plans().empty(), what + ": the group is not offered");
    const QString note = controller.audioComparisonNote();
    check(note.contains(QStringLiteral("The group of copies of \"Duplicate Song\" by Test Artist is not offered"))
              && note.contains(said),
          what + ": which is said: " + note.toStdString());

    CleanupController byHand;
    byHand.planManualMerge(QStringLiteral("engine"), stick.engine(), QStringLiteral("1"), QStringLiteral("2"));
    waitIdle(byHand);
    check(byHand.plansModel()->plans().empty() && byHand.errorMessage().contains(said),
          what + ": picked by hand it is refused: " + byHand.errorMessage().toStdString());
}

// Scans, stages the group and saves; `beforeSave` in between.
template <typename BeforeSave>
QVariantMap cleanUp(const Stick &stick, const std::string &what, bool byHand, BeforeSave beforeSave)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->openSession(registry->libraryIdForPath(stick.engine()),
                                                        QStringLiteral("STICK"), QString(), stick.engine());
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);
    CleanupController controller;
    if (byHand) {
        controller.planManualMerge(QStringLiteral("engine"), stick.engine(), QStringLiteral("1"), QStringLiteral("2"));
    } else {
        controller.scan(QStringLiteral("engine"), stick.engine());
    }
    waitIdle(controller);
    const auto &plans = controller.plansModel()->plans();
    if (plans.size() != 1 || plans.front().survivor.sourceId != "2") {
        stop(what + ": the group is not offered, or keeps the other copy: " + controller.errorMessage().toStdString()
             + controller.audioComparisonNote().toStdString());
    }
    controller.setAllIncluded(true);
    controller.apply();
    beforeSave();
    session->save();
    if (!QTest::qWaitFor([&] { return saved.count() > 0; }, 60000)) {
        stop(what + ": the save never finished");
    }
    waitIdle(controller);
    return saved.front().at(0).toMap();
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        stop("usage: cleanup_kept_file_missing_test <duplicate_engine_library>");
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = argv[1];
    fs::create_directories(seabass::testing::scratchRoot());
    const fs::path scratch = fs::canonical(seabass::testing::scratchRoot()) / "cleanup_kept_file_missing_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    notOffered(freshStick(scratch, fixture, "MISSING", false, true), "file missing",
               QStringLiteral("is not on the stick"));
#ifndef _WIN32
    {
        // A link that leads to itself: something is there, and no look at it
        // says what.
        const Stick stick = freshStick(scratch, fixture, "LOOP", false, true);
        fs::create_symlink(stick.kept().filename(), stick.kept());
        notOffered(stick, "file not readable", QStringLiteral("could not be read from the stick"));
    }
#endif
    for (const bool there : {true, false}) {
        const std::string what = there ? "both files there" : "no file there";
        const Stick stick = freshStick(scratch, fixture, there ? "BOTH" : "NONE", there, there);
        const QVariantMap summary = cleanUp(stick, what, false, [] {});
        check(summary.value(QStringLiteral("error")).toString().isEmpty()
                  && summary.value(QStringLiteral("written")).toInt() == 1,
              what + ": saved: " + summary.value(QStringLiteral("error")).toString().toStdString());
        check(stick.rows() == "2", what + ": the other row is gone: " + stick.rows());
        check(stick.listed() == 1, what + ": its file is listed for deletion");
    }
    for (const bool byHand : {false, true}) {
        const std::string what = byHand ? "file gone before the save, by hand" : "file gone before the save";
        const Stick stick = freshStick(scratch, fixture, byHand ? "GONE-HAND" : "GONE", true, true);
        const QVariantMap summary = cleanUp(stick, what, byHand, [&] { fs::remove(stick.kept()); });
        check(summary.value(QStringLiteral("error")).toString().isEmpty(),
              what + ": no failure: " + summary.value(QStringLiteral("error")).toString().toStdString());
        check(summary.value(QStringLiteral("skipped")).toInt() == 1
                  && summary.value(QStringLiteral("written")).toInt() == 0,
              what + ": counted as skipped");
        check(stick.rows() == "1 2", what + ": both rows are left: " + stick.rows());
        check(stick.listed() == 0, what + ": no file is listed for deletion");
    }
    // The library was written anew on the same stick while the page was open
    // (#626): the number of the row that goes, or of the one that stays, is
    // another song's now.
    for (const char *id : {"1", "2"}) {
        const std::string what = std::string("row ") + id + (*id == '1' ? ", to be removed," : ", kept,") + " is another song now";
        const Stick stick = freshStick(scratch, fixture, std::string("RENUMBERED-") + id, true, true);
        // From the page: the save sees that the library changed since the
        // page read it (#627) and writes nothing at all.
        const QVariantMap summary = cleanUp(stick, what, false, [&] { renumber(stick, id); });
        const QString error = summary.value(QStringLiteral("error")).toString();
        check(error.contains(QStringLiteral("the Engine DJ library has changed on the stick since Seabass read it"))
                  && summary.value(QStringLiteral("written")).toInt() == 0,
              what + ": not saved: " + error.toStdString());
        check(stick.rows() == "1 2", what + ": both rows are left: " + stick.rows());
        check(stick.listed() == 0, what + ": no file is listed for deletion");

        // Past that look, the change asks each row itself.
        const Stick later = freshStick(scratch, fixture, std::string("RENUMBERED-LATER-") + id, true, true);
        CleanupController controller;
        controller.scan(QStringLiteral("engine"), later.engine());
        waitIdle(controller);
        if (controller.plansModel()->plans().size() != 1) {
            stop(what + ": the group is not offered: " + controller.errorMessage().toStdString());
        }
        const std::vector<std::shared_ptr<seabass::gui::PendingChange>> changes = {
            std::make_shared<seabass::gui::CleanupGroupChange>(QStringLiteral("engine"), later.engine(),
                                                               controller.plansModel()->plans().front(), 1)};
        renumber(later, id);
        seabass::application::CancellationToken token;
        seabass::gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), {}, QString(), later.engine());
        const auto result = seabass::gui::runSaveLoop(changes, ctx);
        check(later.rows() == "1 2", what + ", asked by the change: both rows are left: " + later.rows());
        check(later.listed() == 0, what + ", asked by the change: no file is listed for deletion");
        check(result.error.isEmpty() && result.skippedIds.size() == 1 && result.appliedIds == result.skippedIds,
              what + ": left alone, not failed: " + result.error.toStdString());
        check(result.warning.contains(QStringLiteral("\"Duplicate Song\" was not cleaned up"))
                  && result.warning.contains(QStringLiteral("choose anew")),
              what + ": and said: " + result.warning.toStdString());
    }
    // Library Health takes the broken row out by its number as well.
    for (const std::string id : {"", "1", "2"}) {
        const std::string what = id.empty() ? "a repair" : "a repair, row " + id + " another song's now";
        const Stick stick = freshStick(scratch, fixture, "REPAIR-" + id, true, false);
        seabass::domain::LibraryConsistencyIssue issue;
        issue.kind = seabass::domain::LibraryConsistencyIssue::Kind::Repairable;
        for (const auto &track : seabass::gui::LibraryCatalogCache::instance().tracksFor("engine", stick.engine().toStdString())) {
            if (track.sourceId == "2") {
                issue.survivor = track;
            } else {
                issue.brokenGroup.push_back(track);
            }
        }
        if (!issue.survivor || issue.brokenGroup.size() != 1) {
            stop("the two rows could not be read");
        }
        if (!id.empty()) {
            renumber(stick, id);
        }
        const std::vector<std::shared_ptr<seabass::gui::PendingChange>> changes = {
            std::make_shared<seabass::gui::RepairIssueChange>(stick.engine(), issue, 1)};
        seabass::application::CancellationToken token;
        seabass::gui::SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), {}, QString(), stick.engine());
        const auto result = seabass::gui::runSaveLoop(changes, ctx);
        check(result.error.isEmpty(), what + ": no failure: " + result.error.toStdString());
        check(stick.rows() == (id.empty() ? "2" : "1 2"), what + ": the rows left: " + stick.rows());
        check(result.skippedIds.size() == (id.empty() ? 0 : 1), what + ": left alone only where a row is another song's");
        check(result.warning.contains(QStringLiteral("was not repaired")) != id.empty(),
              what + ": which is said: " + result.warning.toStdString());
    }

    fs::remove_all(scratch);
    std::cout << failures << " failures" << std::endl;
    return failures == 0 ? 0 : 1;
}
