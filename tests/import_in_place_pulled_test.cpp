// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #494: the stick pulled while a track is taken in place that waited to be
// deleted by Free Up Space, after it went off that list and before a library
// was written. Carried on, or undone: the person's file is never touched, and
// the list is right for what the libraries say.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>

#include <atomic>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"

#include "engine_change_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

QVariantMap finishOne(QSignalSpy &finished)
{
    if (finished.isEmpty() && !finished.wait(tests::HangLimitMs)) {
        return {{QStringLiteral("error"), QStringLiteral("(not finished)")}};
    }
    return finished.takeFirst().at(0).toMap();
}

std::string errorOf(const QVariantMap &summary)
{
    return summary.value(QStringLiteral("error")).toString().toStdString();
}

int librariesListing(const testing::EngineChangeStick &stick, const fs::path &file)
{
    int in = 0;
    for (const auto &tracks : {infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(),
                               infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(),
                               infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll()}) {
        for (const auto &track : tracks) {
            in += track.filePath == pathToUtf8(file) ? 1 : 0;
        }
    }
    return in;
}

std::atomic<bool> pulled{false};

void pulledMidSave(const fs::path &fixture, bool carryOn)
{
    const std::string name = carryOn ? "carried on" : "undone";
    // The fixture's stick, put into a folder that can be pulled.
    testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_in_place_pulled/stick");
    testing::levelImportCounter(stick);
    fs::path root = testing::scratchRoot() / "import_in_place_pulled" / (carryOn ? "carry-on" : "undo");
    const std::string made = testing::makePullable(root);
    check(made.empty(), name + ": the stick can be pulled " + made);
    // Copied, not renamed: that folder can be on another disk
    // (SEABASS_TEST_STICKS_IN).
    fs::copy(stick.root, root, fs::copy_options::recursive);
    fs::remove_all(stick.root);
    stick.root = root;
    stick.pioneer = root / "PIONEER";
    stick.engine = root / "Engine Library";
    stick.db = pathToUtf8(stick.engine / "Database2" / "m.db");
    fs::path away = root;
    away += ".away";

    const fs::path file = root / "My Music" / "loose.flac";
    fs::create_directories(file.parent_path());
    const std::string bytes(200'000, 'm');
    std::ofstream(file, std::ios::binary) << bytes;
    const auto time = fs::last_write_time(file);
    const auto untouched = [&] { return testing::fileBytes(file) == bytes && fs::last_write_time(file) == time; };
    const fs::path list = infrastructure::paths::stickPendingDeletions(root);
    infrastructure::cleanup::PendingDeletionManifest manifest(pathToUtf8(list), pathToUtf8(root));
    infrastructure::cleanup::PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = pathToUtf8(file);
    entry.backupId = "an earlier save";
    manifest.append(entry);
    const std::string listBefore = testing::fileBytes(list);

    pulled = false;
    EditSessionRegistry::setStickIdentityProbeForTesting([carryOn](const QString &) {
        return EditSessionRegistry::ProbedIdentity{carryOn ? QStringLiteral("uuid-in-place-1") : QStringLiteral("uuid-in-place-2"), true};
    });
    std::string pullFailed;
    bool offTheList = false;
    std::string pulledAt;
    infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep step) {
        if (!pulled && step == infrastructure::DurableStep::Write && path.find("export.pdb") != std::string::npos
            && pathToGenericUtf8(pathFromUtf8(path)).find("/Seabass/") == std::string::npos) {
            offTheList = fs::exists(list) && manifest.list().empty();
            pulledAt = path;
            pullFailed = testing::pullStick(root, away);
            pulled = true;
        }
        return pulled ? EIO : 0;
    });
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(
        testing::scratchRoot() / "import_in_place_pulled" / "locks"));
    LibraryEditSession *session = registry.openSession(carryOn ? QStringLiteral("lib-in-place-1") : QStringLiteral("lib-in-place-2"),
                                                       QStringLiteral("INPLACE"), stick.pioneerPath(), stick.enginePath());
    domain::TrackTags tags;
    tags.title = "Loose";
    domain::AudioFormat audio;
    audio.durationSeconds = 200.0;
    audio.bitrate = 900;
    audio.sampleRateHz = 44100;
    auto change = std::make_unique<ImportTrackChange>(
        pathToUtf8(file), pathToQString(root), stick.pioneerPath(), stick.enginePath(),
        domain::describeImportedTrack(tags, audio, "/My Music/loose.flac", "2026-12-26"),
        QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")}, 1);
    change->takeInPlace();
    check(session->stage(std::move(change)), name + ": staged");
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    const std::string cut = errorOf(finishOne(finished));
    session->setStickPresent(false, QStringLiteral("hardware"));
    check(pulled && pullFailed.empty(), name + ": the stick is away " + pullFailed);
    check(!listBefore.empty() && offTheList, name + ": pulled after the file went off the list, at " + pulledAt);
    check(!cut.empty() && session->interruptedSave() && session->pendingCount() == 1, name + ": the save was cut off: " + cut);

    const std::string back = testing::putStickBack(away, root);
    check(back.empty(), name + ": the stick is back " + back);
    pulled = false;
    infrastructure::setDurableStepFailureForTests({});
    session->setStickPresent(true, QStringLiteral("hardware"));
    check(untouched(), name + ": the file as it was after the pull");
    if (carryOn) {
        session->confirmCarryOn();
        session->save();
        const std::string error = errorOf(finishOne(finished));
        check(error.empty() && session->pendingCount() == 0, name + ": saved: " + error);
        check(librariesListing(stick, file) == 3 && untouched(), name + ": in every library, the file as it was");
        check(manifest.list().empty(), name + ": and not waiting to be deleted");
    } else {
        session->discard();
    }
    session->undoLastSave();
    QVariantMap undone = finishOne(finished);
    if (!undone.value(QStringLiteral("undoQuestion")).toString().isEmpty()) {
        const std::string question = undone.value(QStringLiteral("undoQuestion")).toString().toStdString();
        check(question.find("loose.flac") == std::string::npos, name + ": the file is no part of what Undo asks: " + question);
        session->undoLastSaveOverAsked();
        undone = finishOne(finished);
    }
    check(errorOf(undone).empty(), name + ": Undo ends well: " + errorOf(undone));
    check(untouched() && librariesListing(stick, file) == 0, name + ": Undo leaves the file and takes the rows");
    check(testing::fileBytes(list) == listBefore, name + ": and it waits to be deleted as before");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: import_in_place_pulled_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = testing::scratchRoot() / "import_in_place_pulled";
    const std::string cleared = testing::removeWithSticks(scratch);
    check(cleared.empty(), "cleared " + cleared);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    for (const bool carryOn : {true, false}) {
        try {
            pulledMidSave(pathFromUtf8(argv[1]), carryOn);
        } catch (const std::exception &e) {
            // Said, and red: without this the process ended with no word.
            infrastructure::setDurableStepFailureForTests({});
            check(false, std::string(carryOn ? "carried on" : "undone") + ": ended by an exception: " + e.what());
        }
    }
    testing::removeWithSticks(scratch);
    return failures == 0 ? 0 : 1;
}
