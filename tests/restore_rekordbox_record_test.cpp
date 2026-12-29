// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #476: a stick backup restored over a stick whose Sync after Rekordbox
// Export record (<stick>/Seabass/rekordbox-baseline.tsv.gz) is younger
// than the backup. The record describes the libraries as a later Sync
// left them; the restore brings back older ones. Left on the stick, the
// record makes Sync read the restored rekordbox values as "rekordbox
// changed it" and tick them over what the player wrote. On copies of
// tests/fixtures/anonymized_library only.
//
// 1. Through the planner (RekordboxExportSyncController): one track's
//    rating and hot cue, and one playlist.
//      At backup time rekordbox's export has the rating 4 stars, pad 1 at
//      60 s and no "Playlist 006"; Engine has the player's 2 stars, pad 1
//      at 30 s and "Playlist 006".
//      Then an export that agrees with the player (the fixture's own
//      export.pdb and analysis files back, 2 stars, pad 1 at 30 s), and a
//      Sync saved: the record holds 2 stars, pad 1 at 30 s and the
//      playlist.
//      The backup restored (overlay, the default). Sync is asked again:
//      what it offers must be what it offers with no record at all. The
//      rating a question, not ticked; the cue not ticked onto Engine; the
//      playlist not ticked for deletion from Engine.
// 2. A restore whose music file fails (a folder in its way) still takes
//    the record away: the databases came back.
// 3. A backup that holds no database (music only) leaves the record.
// 4. A backup of the rekordbox library alone takes it away all the same.
// 5. A record that cannot be removed is a warning, and the restore goes on.
// 6. A restore that writes no library file (all are the backup's) leaves
//    the record.
// 7. A restore cancelled before it writes leaves it too.
// 8. A backup of rekordbox's analysis files alone takes it away when one
//    of them is written back.
// 9. A backup with an older record of its own whose write fails leaves no
//    record, not the stick's later one.
// 10. A record that cannot be looked at is a warning (not on Windows).
// 11. A backup that holds a companion (#368) but no record brings its
//     companion back, while the stick's record goes.
// 12. A backup with the stick's record and no companion, a library file
//     written: the companion goes, the record stays (a deletion since the
//     backup wrote the companion and left the record as it was).
// 13. As 12, but the backup holds a companion of its own whose write
//     fails: the stick has no companion, not its stale one.
//
// The record's companion (Seabass/rekordbox-baseline-more.tsv.gz) goes
// with the record in 4, and stays with it in 6 and 7.
//
// In 2, 4, 5 and 7 export.pdb changed since the backup, so the restore
// writes it.
//
// argv[1]: tests/fixtures/anonymized_library. argv[2] (optional): 1 to 13,
// one case alone.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>

#include <algorithm>
#include <chrono>
#include <cassert>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <tuple>
#include <vector>

// Before sqlite3.h (engine_change_fixture.hpp), as in
// rekordbox_export_sync_controller_test.cpp.
#include "onelibrary_rows_fixture.hpp"
#include "leave_out_unticked.hpp"

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "scratch_path.hpp"

using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::RekordboxExportSyncController;
using seabass::gui::RekordboxExportSyncListModel;
using Section = RekordboxExportSyncListModel::Section;
using Row = RekordboxExportSyncListModel::Row;
namespace fs = std::filesystem;
namespace testing = seabass::testing;
namespace app = seabass::application;
namespace d = seabass::domain;

namespace
{

constexpr const char *EngineTrack = "6";  // EngineTrackId, analysed
constexpr const char *PlaylistName = "Playlist 006";

void analyze(RekordboxExportSyncController &controller, const testing::EngineChangeStick &stick)
{
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    controller.analyze(QStringLiteral("TEST"), stick.pioneerPath(), stick.enginePath());
    assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << "analysis: " << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty() && controller.analyzed());
}

LibraryEditSession *sessionOf(const testing::EngineChangeStick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    assert(session);
    return session;
}

const char *sectionName(Section section)
{
    switch (section) {
    case Section::Conflicts: return "conflicts";
    case Section::Playlists: return "playlists";
    case Section::TracksToAdd: return "tracksToAdd";
    case Section::TracksToRemove: return "tracksToRemove";
    case Section::Membership: return "membership";
    case Section::MetadataToEngine: return "metadataToEngine";
    case Section::CuesToEngine: return "cuesToEngine";
    case Section::RestoresToRekordbox: return "restoresToRekordbox";
    case Section::EngineOwnKept: return "engineOwnKept";
    case Section::EngineOnlyPlaylists: return "engineOnlyPlaylists";
    default: return "other";
    }
}

// What the page shows of one subject: each row's section, kind, whether
// it is ticked and whether it is a question.
using Shown = std::multiset<std::tuple<std::string, std::string, bool, bool>>;

struct Subject
{
    std::string ratingKey;
    std::string cuePathKey;  // cue:*:<pathKey>
    std::uint32_t playlistId = 0;
    std::string playlistName;
};

bool isCueKeyOf(const std::string &key, const std::string &pathKey)
{
    const auto parsed = d::parseItemKey(key);
    return parsed && parsed->pathKey == pathKey
        && (parsed->kind == d::ItemKey::Kind::HotCue || parsed->kind == d::ItemKey::Kind::MemoryCue
            || parsed->kind == d::ItemKey::Kind::MemoryLoop);
}

bool isPlaylistKeyOf(const std::string &key, std::uint32_t id)
{
    const auto parsed = d::parseItemKey(key);
    return parsed && parsed->playlistId == id
        && (parsed->kind == d::ItemKey::Kind::Playlist || parsed->kind == d::ItemKey::Kind::Order);
}

struct Offer
{
    Shown rating;
    Shown cue;
    Shown playlist;
    bool hasBaseline = false;
    std::vector<std::string> reasons;  // each row's reason, as the page says it
};

void add(Offer &offer, Shown &shown, const Row &row)
{
    offer.reasons.push_back(std::string(sectionName(row.section)) + ": " + row.header.reasonText);
    shown.emplace(sectionName(row.section), row.kind.toStdString(), row.included, row.conflict.has_value() || !row.group.empty());
}

Offer offerOf(RekordboxExportSyncController &controller, const Subject &subject)
{
    Offer offer;
    offer.hasBaseline = controller.hasBaseline();
    for (const Row &row : controller.rows()->rows()) {
        if (row.header.key == subject.ratingKey) {
            add(offer, offer.rating, row);
        }
        bool cue = isCueKeyOf(row.header.key, subject.cuePathKey);
        for (const auto &item : row.header.cueItems) {
            cue = cue || isCueKeyOf(item.key, subject.cuePathKey);
        }
        if (cue) {
            add(offer, offer.cue, row);
        }
        if (isPlaylistKeyOf(row.header.key, subject.playlistId)
            || (row.section == Section::EngineOnlyPlaylists && row.title.toStdString() == subject.playlistName)) {
            add(offer, offer.playlist, row);
        }
    }
    return offer;
}

void print(const char *what, const Shown &shown)
{
    std::cout << "    " << what << ":";
    if (shown.empty()) {
        std::cout << " (nothing)";
    }
    for (const auto &[section, kind, ticked, question] : shown) {
        std::cout << " [" << section << " " << kind << (ticked ? " TICKED" : " not ticked")
                  << (question ? " question" : "") << "]";
    }
    std::cout << "\n";
}

void print(const char *title, const Offer &offer)
{
    std::cout << "  " << title << " (record: " << (offer.hasBaseline ? "yes" : "no") << ")\n";
    print("rating", offer.rating);
    print("cue", offer.cue);
    print("playlist", offer.playlist);
    for (const std::string &reason : offer.reasons) {
        std::cout << "      why: " << reason << "\n";
    }
}

bool anyTicked(const Shown &shown)
{
    return std::any_of(shown.begin(), shown.end(), [](const auto &row) { return std::get<2>(row); });
}

app::BackupStickOptions backupOptions(const fs::path &stickRoot, const fs::path &archive)
{
    app::BackupStickOptions options;
    options.stickRoot = stickRoot;
    options.archivePath = archive;
    options.stickIdentifier = "uuid-476";
    options.stickLabel = "STICK";
    return options;
}

void backUp(const fs::path &stickRoot, const fs::path &archive)
{
    fs::create_directories(archive.parent_path());
    const app::BackupStickOutcome outcome = app::BackupStick::execute(backupOptions(stickRoot, archive));
    if (outcome.status != app::BackupOutcomeStatus::Complete) {
        std::cerr << "backup: status " << static_cast<int>(outcome.status) << "\n";
    }
    assert(outcome.status == app::BackupOutcomeStatus::Complete);
}

app::RestoreSummary restore(const fs::path &archive, const fs::path &stickRoot,
                            const std::function<void(app::RestoreOptions &)> &adjust = {})
{
    app::RestoreOptions options;
    options.archivePath = archive;
    options.targetRoot = stickRoot;  // overlay: exact stays false, the page's default
    if (adjust) {
        adjust(options);
    }
    app::RestoreSummary summary = app::RestoreStickBackup::execute(options);
    std::cout << "  restore: status " << static_cast<int>(summary.status) << " (" << summary.message << "), "
              << summary.filesWritten
              << " written, " << summary.writeErrors.size() << " write errors, " << summary.rejected.size()
              << " rejected, " << summary.warnings.size() << " warnings\n";
    for (const std::string &error : summary.writeErrors) {
        std::cout << "    write error: " << error << "\n";
    }
    for (const std::string &warning : summary.warnings) {
        std::cout << "    warning: " << warning << "\n";
    }
    return summary;
}

d::Track rekordboxTrackOf(const testing::EngineChangeStick &stick, const std::string &filename)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer));
    for (const auto &track : reader.readAll()) {
        if (track.filename == filename) {
            return track;
        }
    }
    assert(false && "rekordbox lists Engine's track");
    return {};
}

std::vector<d::CuePoint> withPadOneAt(const std::vector<d::CuePoint> &cues, double ms)
{
    std::vector<d::CuePoint> out;
    for (const d::CuePoint &cue : cues) {
        if (cue.kind != d::CuePoint::Kind::Hot) {
            out.push_back(cue);
        }
    }
    out.push_back(d::CuePoint{d::CuePoint::Kind::Hot, 1, ms, "", ""});
    return out;
}

std::uint32_t rekordboxPlaylistId(const testing::EngineChangeStick &stick, const std::string &name)
{
    seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
    for (const auto &node : pdb.playlistTree()) {
        if (node.parentId == 0 && !node.isFolder && node.name == name) {
            return node.id;
        }
    }
    assert(false && "rekordbox has the playlist at the top level");
    return 0;
}

void setRekordboxRating(const testing::EngineChangeStick &stick, const d::Track &track, int stars)
{
    seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
    assert(pdb.setTrackRating(static_cast<std::uint32_t>(std::stoul(track.sourceId)), stars));
    assert(pdb.commit());
}

// 1.
void testPlannerAfterRestore(const fs::path &fixture)
{
    std::cout << "case 1: Sync after a restore of a backup older than the record\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_planner");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_planner_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    const std::string pioneer = pathToUtf8(stick.pioneer);

    const std::string filename = testing::sqlRows(stick.db, std::string("SELECT filename FROM Track WHERE id = ") + EngineTrack + ";")
                                     .at(0)
                                     .at(0);
    const d::Track track = rekordboxTrackOf(stick, filename);
    const std::uint32_t playlistId = rekordboxPlaylistId(stick, PlaylistName);
    assert(testing::sqlRows(stick.db, std::string("SELECT id FROM Playlist WHERE parentListId = 0 AND title = '") + PlaylistName + "';")
               .size()
           == 1);
    const Subject subject{d::ratingItemKey(testing::keyOf(stick, track)), testing::keyOf(stick, track), playlistId,
                          PlaylistName};
    std::cout << "  track \"" << track.title << "\" (rekordbox " << track.sourceId << ", Engine " << EngineTrack
              << "), playlist " << PlaylistName << " (rekordbox " << playlistId << ")\n";

    // The fixture's own export, kept for the later export below.
    const fs::path aside = testing::scratchRoot() / "restore_record_476_planner_export";
    fs::remove_all(aside);
    fs::create_directories(aside);
    const fs::path pdbFile = stick.pioneer / "rekordbox" / "export.pdb";
    fs::copy_file(pdbFile, aside / "export.pdb");
    const std::vector<std::string> cueFiles = seabass::infrastructure::rekordbox::rekordboxCueFilesFor(pioneer, track.analysisFile);
    for (std::size_t i = 0; i < cueFiles.size(); ++i) {
        fs::copy_file(pathFromUtf8(cueFiles[i]), aside / std::to_string(i));
    }

    // Backup time: rekordbox's export has A, Engine the player's B.
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(pdbFile));
        assert(pdb.setTrackRating(static_cast<std::uint32_t>(std::stoul(track.sourceId)), 4));
        assert(pdb.deletePlaylist(playlistId) == 1);
        assert(pdb.commit());
    }
    seabass::infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeHotCues(track.sourceId, withPadOneAt(track.cues, 60000.0));
    {
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter engine(stick.engineUtf8());
        engine.writeRating(EngineTrack, 2);
        engine.writeHotCues(EngineTrack, {d::CuePoint{d::CuePoint::Kind::Hot, 1, 30000.0, "", ""}});
    }
    assert(!fs::exists(testing::baselineFileOf(stick)) && "no record at backup time");
    RekordboxExportSyncController controller;
    analyze(controller, stick);
    const Offer atBackup = offerOf(controller, subject);
    print("Sync at backup time", atBackup);
    backUp(stick.root, archive);

    // A later export that agrees with the player: the fixture's export
    // back, with the player's rating; and a Sync saved, for the record.
    fs::copy_file(aside / "export.pdb", pdbFile, fs::copy_options::overwrite_existing);
    for (std::size_t i = 0; i < cueFiles.size(); ++i) {
        fs::copy_file(aside / std::to_string(i), pathFromUtf8(cueFiles[i]), fs::copy_options::overwrite_existing);
    }
    setRekordboxRating(stick, track, 2);
    seabass::infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeHotCues(track.sourceId, withPadOneAt(track.cues, 30000.0));
    analyze(controller, stick);
    print("Sync after the later export", offerOf(controller, subject));
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    seabass::testing::stageLeavingOut(controller);
    LibraryEditSession *session = sessionOf(stick);
    {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }) && "the save finished");
        assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "save: " << summary.value("error").toString().toStdString() << "\n";
        }
        assert(summary.value("error").toString().isEmpty());
    }
    {
        const auto record = testing::readBaseline(stick);
        assert(record && "the Sync recorded the stick");
        const d::BaselineTrack *row = record->findTrack(testing::keyOf(stick, track));
        assert(row && row->rating == 2 && "the record holds the player's rating, agreed");
        assert(std::any_of(record->playlists.begin(), record->playlists.end(),
                           [&](const d::BaselinePlaylist &p) { return p.id == playlistId; })
               && "and the playlist");
        std::cout << "  record at sequence " << record->pdbSequence << ": " << record->tracks.size() << " tracks, "
                  << record->playlists.size() << " playlists; the track at " << *row->rating << " stars, "
                  << row->cues.size() << " cue(s)\n";
    }

    // The backup restored, the page's default.
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored);
    std::cout << "  record after the restore: " << (fs::exists(testing::baselineFileOf(stick)) ? "still there" : "gone")
              << "\n";

    analyze(controller, stick);
    const Offer after = offerOf(controller, subject);
    print("Sync after the restore", after);
    // What Sync offers with no record at all, on the same stick.
    Offer reference = after;
    const fs::path record = testing::baselineFileOf(stick);
    if (fs::exists(record)) {
        const fs::path moved = aside / "record.tsv.gz";
        fs::rename(record, moved);
        analyze(controller, stick);
        reference = offerOf(controller, subject);
        fs::rename(moved, record);
    }
    print("Sync with no record", reference);

    assert(!reference.hasBaseline);
    assert(!anyTicked(reference.rating) && !anyTicked(reference.cue) && !anyTicked(reference.playlist)
           && "with no record nothing of the three is ticked over the player's");
    int failed = 0;
    const auto expect = [&failed](bool ok, const char *what) {
        if (!ok) {
            std::cout << "  FAIL: " << what << "\n";
            ++failed;
        }
    };
    expect(!anyTicked(after.rating), "the restored rekordbox rating is not ticked over the player's");
    expect(after.rating == reference.rating, "the rating is offered as with no record");
    expect(!anyTicked(after.cue), "the restored rekordbox cue is not ticked over the player's");
    expect(after.cue == reference.cue, "the cue is offered as with no record");
    expect(!anyTicked(after.playlist), "Engine's playlist is not ticked for deletion");
    expect(after.playlist == reference.playlist, "the playlist is offered as with no record");
    expect(!after.hasBaseline, "Sync reads the stick as having no record");
    assert(failed == 0);
    std::cout << "case 1 (#476: rating, cue and playlist after the restore, as with no record) OK\n";
}

d::RekordboxBaseline someRecord(const testing::EngineChangeStick &stick)
{
    d::RekordboxBaseline record;
    record.pdbSequence = testing::pdbSequence(stick);
    return record;
}

void writeFile(const fs::path &file, const std::string &content)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << content;
}

std::string readFile(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The record's companion (#368). Its bytes are not read by the restore.
fs::path companionOf(const testing::EngineChangeStick &stick)
{
    return seabass::infrastructure::paths::stickRekordboxBaselineMore(stick.root);
}

// A save since the backup: export.pdb changed (a rating), a minute later,
// as a save that is not in the same second as the backup: the restore
// tells files apart by size and time. The restore writes it back.
void rekordboxChangedSinceBackup(const testing::EngineChangeStick &stick)
{
    setRekordboxRating(stick, testing::rekordboxTracks(stick, 1).front(), 5);
    const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
    fs::last_write_time(pdb, fs::last_write_time(pdb) + std::chrono::minutes(1));
}

// 2.
void testMusicFails(const fs::path &fixture)
{
    std::cout << "case 2: a restore whose music file fails\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_music_fails");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_music_fails_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    const fs::path music = stick.root / "Contents" / "fails.mp3";
    writeFile(music, std::string(5000, 'm'));
    backUp(stick.root, archive);
    rekordboxChangedSinceBackup(stick);
    testing::plantBaseline(stick, someRecord(stick));
    assert(fs::exists(testing::baselineFileOf(stick)));
    // The music file gone, and a folder at its place: its write fails.
    fs::remove(music);
    writeFile(music / "in the way", "x");
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(!summary.writeErrors.empty() && "the music file could not be written");
    const bool gone = !fs::exists(testing::baselineFileOf(stick));
    std::cout << "  record after the restore: " << (gone ? "gone" : "still there") << "\n";
    assert(gone && "the databases came back, so the record the backup lacks goes, whatever else failed");
    std::cout << "case 2 (a failed music file does not keep the record) OK\n";
}

// 3.
void testNoDatabases(const fs::path &fixture)
{
    std::cout << "case 3: a backup that holds no database\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_no_databases");
    const fs::path musicOnly = testing::scratchRoot() / "restore_record_476_music_only";
    fs::remove_all(musicOnly);
    writeFile(musicOnly / "Contents" / "only.mp3", std::string(7000, 'o'));
    const fs::path archive = testing::scratchRoot() / "restore_record_476_no_databases_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    backUp(musicOnly, archive);
    testing::plantBaseline(stick, someRecord(stick));
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored);
    assert(fs::exists(stick.root / "Contents" / "only.mp3"));
    const bool kept = fs::exists(testing::baselineFileOf(stick));
    std::cout << "  record after the restore: " << (kept ? "still there" : "gone") << "\n";
    assert(kept && "no library came back, so the record still describes the stick");
    assert(testing::readBaseline(stick).has_value());
    fs::remove_all(musicOnly);
    std::cout << "case 3 (a backup without a database leaves the record) OK\n";
}

// 4. A backup of the rekordbox library alone: one library comes back,
//    and the record goes all the same.
void testOneLibrary(const fs::path &fixture)
{
    std::cout << "case 4: a backup that holds only the rekordbox library\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_one_library");
    const fs::path rekordboxOnly = testing::scratchRoot() / "restore_record_476_rekordbox_only";
    fs::remove_all(rekordboxOnly);
    fs::create_directories(rekordboxOnly);
    fs::copy(stick.pioneer, rekordboxOnly / "PIONEER", fs::copy_options::recursive);
    const fs::path archive = testing::scratchRoot() / "restore_record_476_one_library_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    backUp(rekordboxOnly, archive);
    rekordboxChangedSinceBackup(stick);
    testing::plantBaseline(stick, someRecord(stick));
    writeFile(companionOf(stick), "the companion of a later save");
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored && summary.warnings.empty());
    const bool gone = !fs::exists(testing::baselineFileOf(stick));
    const bool companionGone = !fs::exists(companionOf(stick));
    std::cout << "  record after the restore: " << (gone ? "gone" : "still there") << ", its companion: "
              << (companionGone ? "gone" : "still there") << "\n";
    assert(gone && "the rekordbox library came back, so the record goes");
    assert(companionGone && "and its companion with it");
    fs::remove_all(rekordboxOnly);
    std::cout << "case 4 (one library back takes the record away too) OK\n";
}

// 5. The record cannot be removed (a folder with a file in it stands at
//    its place): the restore goes on and says so.
void testRecordStays(const fs::path &fixture)
{
    std::cout << "case 5: a record that cannot be removed\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_cannot_remove");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_cannot_remove_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    backUp(stick.root, archive);
    rekordboxChangedSinceBackup(stick);
    const fs::path record = testing::baselineFileOf(stick);
    writeFile(record / "in the way", "x");
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::RestoredWithProblems);
    assert(summary.writeErrors.empty());
    assert(std::any_of(summary.warnings.begin(), summary.warnings.end(),
                       [](const std::string &w) {
                           return w.find("Seabass/rekordbox-baseline.tsv.gz, the record of the last Sync after "
                                         "rekordbox Export, does not describe the libraries this backup brings back and "
                                         "could not be removed: ")
                               == 0;
                       })
           && "the warning names the record");
    assert(fs::exists(record));
    std::cout << "case 5 (a record that stays is a warning) OK\n";
}


// 6. Every library file on the stick is the backup's: the restore writes
//    none of them, so the record still describes the stick and stays.
//    Without it, Sync would tick what only rekordbox has as added there.
void testLibrariesUnchanged(const fs::path &fixture)
{
    std::cout << "case 6: a restore that writes no library file\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_unchanged");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_unchanged_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    const fs::path music = stick.root / "Contents" / "gone.mp3";
    writeFile(music, std::string(6000, 'g'));
    backUp(stick.root, archive);
    testing::plantBaseline(stick, someRecord(stick));
    writeFile(companionOf(stick), "the companion of a later save");
    fs::remove(music);  // the restore has something to write, but no library file
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored);
    assert(summary.filesWritten == 1 && fs::exists(music));
    const bool kept = fs::exists(testing::baselineFileOf(stick));
    const bool companionKept = fs::exists(companionOf(stick));
    std::cout << "  record after the restore: " << (kept ? "still there" : "gone") << ", its companion: "
              << (companionKept ? "still there" : "gone") << "\n";
    assert(kept && "no library file was written, so the record stays");
    assert(companionKept && "and its companion with it");
    std::cout << "case 6 (libraries as the backup has them leave the record) OK\n";
}


// 7. A restore cancelled before it writes: the stick as it was, the
//    record included, though the restore would have written export.pdb.
void testCancelled(const fs::path &fixture)
{
    std::cout << "case 7: a restore cancelled before it writes\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_cancelled");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_cancelled_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    backUp(stick.root, archive);
    rekordboxChangedSinceBackup(stick);
    testing::plantBaseline(stick, someRecord(stick));
    writeFile(companionOf(stick), "the companion of a later save");
    // Cancelled once the restore has the stick and plans: a token
    // cancelled from the start stops it before it has the stick.
    app::CancellationToken cancel;
    const app::RestoreSummary summary = restore(archive, stick.root, [&cancel](app::RestoreOptions &options) {
        options.cancel = cancel;
        options.onProgress = [cancel](const app::RestoreProgress &) mutable { cancel.cancel(); };
    });
    const bool kept = fs::exists(testing::baselineFileOf(stick));
    const bool companionKept = fs::exists(companionOf(stick));
    std::cout << "  record after the restore: " << (kept ? "still there" : "gone") << ", its companion: "
              << (companionKept ? "still there" : "gone") << "\n";
    assert(companionKept && "a cancelled restore touches nothing, the record's companion neither");
    assert(kept && "nor the record");
    assert(summary.status == app::RestoreSummary::Status::Cancelled);
    assert(summary.stickUntouched && summary.filesWritten == 0);
    std::cout << "case 7 (a cancel before the first write leaves the record) OK\n";
}


// 8. A backup of rekordbox's analysis files alone (a first backup that
//    stopped before the databases): one of them written back takes the
//    record away, for the cues are in them.
void testAnalysisFilesOnly(const fs::path &fixture)
{
    std::cout << "case 8: a backup that holds only rekordbox's analysis files\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_analysis_only");
    const fs::path analysisOnly = testing::scratchRoot() / "restore_record_476_analysis_only_source";
    fs::remove_all(analysisOnly);
    fs::create_directories(analysisOnly / "PIONEER");
    fs::copy(stick.pioneer / "USBANLZ", analysisOnly / "PIONEER" / "USBANLZ", fs::copy_options::recursive);
    // With the times they have on the stick: fs::copy gives a file the time of
    // the copy, and then every one of them looks changed.
    for (const auto &entry : fs::recursive_directory_iterator(stick.pioneer / "USBANLZ")) {
        if (entry.is_regular_file()) {
            fs::last_write_time(analysisOnly / "PIONEER" / fs::relative(entry.path(), stick.pioneer),
                                entry.last_write_time());
        }
    }
    const fs::path archive = testing::scratchRoot() / "restore_record_476_analysis_only_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    backUp(analysisOnly, archive);
    // One analysis file changed on the stick since (a minute later).
    fs::path changed;
    for (const auto &entry : fs::recursive_directory_iterator(stick.pioneer / "USBANLZ")) {
        if (entry.is_regular_file()) {
            changed = entry.path();
            break;
        }
    }
    assert(!changed.empty());
    // A hard link to the committed fixture (fixture_copy.hpp): its own copy
    // first, or the fixture's file would be re-timed with it.
    const fs::path committed = fixture / "rekordbox" / fs::relative(changed, stick.pioneer);
    const fs::file_time_type committedTime = fs::last_write_time(committed);
    testing::ownAnalysisFile(changed);
    fs::last_write_time(changed, fs::last_write_time(changed) + std::chrono::minutes(1));
    assert(fs::last_write_time(committed) == committedTime && "the committed fixture's file keeps its time");
    testing::plantBaseline(stick, someRecord(stick));
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored && summary.filesWritten == 1);
    const bool gone = !fs::exists(testing::baselineFileOf(stick));
    std::cout << "  record after the restore: " << (gone ? "gone" : "still there") << "\n";
    assert(gone && "an analysis file came back, so the record goes");
    fs::remove_all(analysisOnly);
    std::cout << "case 8 (an analysis file written back takes the record away) OK\n";
}


// 9. The backup holds a record of its own, older than the stick's, and
//    writing it fails (its bytes in the backup damaged): the stick's later
//    record must not stay over the older libraries. Restored again from
//    the backup made whole, the backup's record is the stick's.
void flipByteOfEntry(const fs::path &archive, const std::string &name)
{
    std::uint64_t at = 0;
    {
        seabass::infrastructure::stick_backup::PosixArchiveFile file(
            archive, seabass::infrastructure::stick_backup::PosixArchiveFile::OpenMode::ReadOnly);
        const auto reader = seabass::infrastructure::stick_backup::Zip64Reader::open(file);
        bool found = false;
        for (std::size_t i = 0; i < reader.entries().size(); ++i) {
            if (reader.entries()[i].name == name) {
                assert(reader.entries()[i].compressedSize > 20);
                at = reader.dataOffset(i) + reader.entries()[i].compressedSize / 2;
                found = true;
            }
        }
        assert(found && "the backup holds the entry");
    }
    std::fstream bytes(archive, std::ios::in | std::ios::out | std::ios::binary);
    bytes.seekg(static_cast<std::streamoff>(at));
    char c = 0;
    bytes.get(c);
    bytes.seekp(static_cast<std::streamoff>(at));
    bytes.put(static_cast<char>(c ^ 0x5a));
    assert(bytes.good());
}

void testBackupRecordFails(const fs::path &fixture)
{
    std::cout << "case 9: the backup's own record cannot be written\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_own_record");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_own_record_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    d::RekordboxBaseline older = someRecord(stick);
    testing::plantBaseline(stick, older);
    backUp(stick.root, archive);
    d::RekordboxBaseline later = someRecord(stick);
    later.pdbSequence = older.pdbSequence + 7;
    testing::plantBaseline(stick, later);
    const fs::path record = testing::baselineFileOf(stick);
    fs::last_write_time(record, fs::last_write_time(record) + std::chrono::minutes(1));
    const std::string entry = "Seabass/rekordbox-baseline.tsv.gz";
    flipByteOfEntry(archive, entry);
    const app::RestoreSummary failed = restore(archive, stick.root);
    assert(std::any_of(failed.writeErrors.begin(), failed.writeErrors.end(),
                       [&entry](const std::string &error) { return error.find(entry) != std::string::npos; })
           && "the backup's record could not be written");
    const bool gone = !fs::exists(record);
    std::cout << "  record after the restore: " << (gone ? "gone" : "still there") << "\n";
    assert(gone && "the stick's later record does not stay when the backup's fails");
    flipByteOfEntry(archive, entry);  // whole again
    const app::RestoreSummary again = restore(archive, stick.root);
    assert(again.writeErrors.empty());
    const auto restored = testing::readBaseline(stick);
    assert(restored && restored->pdbSequence == older.pdbSequence && "the backup's own record");
    std::cout << "  restored again: the backup's record, at sequence " << restored->pdbSequence << "\n";
    std::cout << "case 9 (a failed write of the backup's record leaves no record) OK\n";
}


#ifndef _WIN32
// 10. The record cannot be looked at (its folder a link to itself, so
//     every look inside it fails): a warning, as when it cannot be
//     removed. Not on Windows, where making a link needs a privilege.
void testRecordUnreadable(const fs::path &fixture)
{
    std::cout << "case 10: a record that cannot be looked at\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_cannot_look");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_cannot_look_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    backUp(stick.root, archive);
    rekordboxChangedSinceBackup(stick);
    const fs::path folder = testing::baselineFileOf(stick).parent_path();
    fs::remove_all(folder);
    fs::create_directory_symlink(folder.filename(), folder);
    const app::RestoreSummary summary = restore(archive, stick.root);
    const bool warned = std::any_of(summary.warnings.begin(), summary.warnings.end(), [](const std::string &w) {
        return w.find("Seabass/rekordbox-baseline.tsv.gz, the record of the last Sync after rekordbox Export, does not "
                      "describe the libraries this backup brings back and could not be looked at: ")
            == 0;
    });
    std::cout << "  warned: " << (warned ? "yes" : "no") << "\n";
    assert(warned && "a record that cannot be looked at is said");
    fs::remove(folder);
    std::cout << "case 10 (a record that cannot be looked at is a warning) OK\n";
}
#endif


// 11. The backup holds a companion but no record (the record removed
//     after a save, the companion kept): the stick's later record goes as
//     the libraries come back, and the backup's companion comes back
//     with them. Restored again, the companion already the backup's
//     stays.
void testBackupCompanionWithoutRecord(const fs::path &fixture)
{
    std::cout << "case 11: a backup with a companion but no record\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_own_companion");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_own_companion_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    const std::string backupsCompanion = "the backup's companion";
    writeFile(companionOf(stick), backupsCompanion);
    assert(!fs::exists(testing::baselineFileOf(stick)));
    backUp(stick.root, archive);
    rekordboxChangedSinceBackup(stick);
    testing::plantBaseline(stick, someRecord(stick));
    writeFile(companionOf(stick), "the companion of a later save, longer");
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored && summary.warnings.empty());
    const bool gone = !fs::exists(testing::baselineFileOf(stick));
    const std::string companion = readFile(companionOf(stick));
    std::cout << "  record after the restore: " << (gone ? "gone" : "still there") << ", its companion: \""
              << companion << "\"\n";
    assert(gone && "the libraries came back, so the record the backup lacks goes");
    assert(companion == backupsCompanion && "the backup's companion comes back");
    // Again, with the companion on the stick already the backup's: the
    // restore does not write it, so it must not be taken away either.
    rekordboxChangedSinceBackup(stick);
    testing::plantBaseline(stick, someRecord(stick));
    const app::RestoreSummary again = restore(archive, stick.root);
    assert(again.status == app::RestoreSummary::Status::Restored && again.warnings.empty());
    assert(!fs::exists(testing::baselineFileOf(stick)));
    const bool companionKept = fs::exists(companionOf(stick));
    std::cout << "  again, the backup's companion on the stick: " << (companionKept ? "still there" : "gone") << "\n";
    assert(companionKept && readFile(companionOf(stick)) == backupsCompanion
           && "the backup's companion, already on the stick, stays");
    std::cout << "case 11 (a backup's companion without a record comes back) OK\n";
}


// Bytes that do not compress to almost nothing, so a flipped byte in the
// middle of the archive entry lands in its data.
std::string noise(std::size_t size, unsigned seed)
{
    std::string out(size, '\0');
    unsigned x = seed * 2654435761u + 1;
    for (char &c : out) {
        x = x * 1103515245u + 12345u;
        c = static_cast<char>('a' + (x >> 16) % 26);
    }
    return out;
}

// 12. The backup holds the stick's record and no companion. Since the
//     backup a track was deleted: the companion written, the record left
//     as it was. The restore brings the track back (export.pdb written):
//     the record stays, the companion goes.
void testCompanionGoesRecordStays(const fs::path &fixture)
{
    std::cout << "case 12: an unchanged record, no companion in the backup, a library written\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_companion_alone");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_companion_alone_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    testing::plantBaseline(stick, someRecord(stick));
    backUp(stick.root, archive);
    const std::string recordBytes = readFile(testing::baselineFileOf(stick));
    rekordboxChangedSinceBackup(stick);
    writeFile(companionOf(stick), "the companion of a later save: a track deleted");
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(summary.status == app::RestoreSummary::Status::Restored && summary.warnings.empty());
    const bool kept = fs::exists(testing::baselineFileOf(stick));
    const bool companionGone = !fs::exists(companionOf(stick));
    std::cout << "  record after the restore: " << (kept ? "still there" : "gone") << ", its companion: "
              << (companionGone ? "gone" : "still there") << "\n";
    assert(kept && readFile(testing::baselineFileOf(stick)) == recordBytes && "the backup's record, unchanged, stays");
    assert(companionGone && "a library came back, so the companion the backup lacks goes");
    std::cout << "case 12 (a library written takes the companion away, the unchanged record stays) OK\n";
}

// 13. As 12, but the backup holds a companion of its own, other than the
//     stick's, and its write fails (a byte of its entry damaged): the
//     stick's later companion does not stay over the older libraries.
void testBackupCompanionFails(const fs::path &fixture)
{
    std::cout << "case 13: the backup's own companion cannot be written\n";
    const auto stick = testing::makeEngineChangeStick(fixture, "restore_record_476_own_companion_fails");
    const fs::path archive = testing::scratchRoot() / "restore_record_476_own_companion_fails_backups" / "STICK.zip";
    fs::remove_all(archive.parent_path());
    testing::plantBaseline(stick, someRecord(stick));
    writeFile(companionOf(stick), noise(4000, 13));
    backUp(stick.root, archive);
    rekordboxChangedSinceBackup(stick);
    writeFile(companionOf(stick), "the companion of a later save: a track deleted");
    const std::string entry = "Seabass/rekordbox-baseline-more.tsv.gz";
    flipByteOfEntry(archive, entry);
    const app::RestoreSummary summary = restore(archive, stick.root);
    assert(std::any_of(summary.writeErrors.begin(), summary.writeErrors.end(),
                       [&entry](const std::string &error) { return error.find(entry) != std::string::npos; })
           && "the backup's companion could not be written");
    const bool companionGone = !fs::exists(companionOf(stick));
    std::cout << "  companion after the restore: " << (companionGone ? "gone" : "still there") << "\n";
    assert(companionGone && "the stick's later companion does not stay when the backup's fails");
    assert(fs::exists(testing::baselineFileOf(stick)) && "the unchanged record stays");
    std::cout << "case 13 (a failed write of the backup's companion leaves no companion) OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    std::cout << std::unitbuf;  // every line out before a failed assert ends the run
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: restore_rekordbox_record_test <tests/fixtures/anonymized_library> [1-13]\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "restore_rekordbox_record_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    testing::everyScratchFolderIsAStick();
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);

    const std::string which = argc >= 3 ? argv[2] : "";
    if (which.empty() || which == "1") {
        testPlannerAfterRestore(fixture);
    }
    if (which.empty() || which == "2") {
        testMusicFails(fixture);
    }
    if (which.empty() || which == "3") {
        testNoDatabases(fixture);
    }
    if (which.empty() || which == "4") {
        testOneLibrary(fixture);
    }
    if (which.empty() || which == "5") {
        testRecordStays(fixture);
    }
    if (which.empty() || which == "6") {
        testLibrariesUnchanged(fixture);
    }
    if (which.empty() || which == "7") {
        testCancelled(fixture);
    }
    if (which.empty() || which == "8") {
        testAnalysisFilesOnly(fixture);
    }
    if (which.empty() || which == "9") {
        testBackupRecordFails(fixture);
    }
#ifndef _WIN32
    if (which.empty() || which == "10") {
        testRecordUnreadable(fixture);
    }
#endif
    if (which.empty() || which == "11") {
        testBackupCompanionWithoutRecord(fixture);
    }
    if (which.empty() || which == "12") {
        testCompanionGoesRecordStays(fixture);
    }
    if (which.empty() || which == "13") {
        testBackupCompanionFails(fixture);
    }
    std::cout << "restore_rekordbox_record_test: all cases OK\n";
    return 0;
}
