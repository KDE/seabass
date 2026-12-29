// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The origin ledger in saves that are not Sync after Rekordbox Export's
// own: runSaveLoop merges what a save wrote onto the rekordbox side into
// the stick's baseline as Seabass's, and advances the baseline's sequence
// only when it was current at save start. On a copy of the anonymized
// fixture with both catalogs and the import counter levelled (export.pdb
// at 15132); the baseline planted by hand, two tracks each with one pad at
// 4000 ms of rekordbox origin, the first rated 1.
//
// 1. A Sync save onto a rekordbox track over a current baseline: the
//    track's cues are the written set, of Seabass origin; the sequence is
//    export.pdb's after the save (a cue write leaves it at 15132).
// 2. A Restore Metadata save (cues and a rating onto rekordbox) over a
//    current baseline: the rating write stamps export.pdb 15133, and the
//    baseline advances to it, with the cues and the rating of Seabass
//    origin. Undo puts the baseline back byte for byte.
// 3. The same save over a stale baseline (sequence 100: rekordbox
//    exported since): the ledger is merged and the sequence stays 100.
// 4. A save with only Engine writes leaves the baseline byte for byte.
// 5. A playlist made on the rekordbox side over a current baseline
//    (#404): no cue, rating or comment written, but export.pdb's sequence
//    moves, and the baseline follows it, or the record is behind
//    after Seabass's own save. The tracks are left as they were.
//    Undo puts the baseline back byte for byte.
// 6. The same save over a stale baseline: the file is left byte for byte.
// 7. A playlist made in Engine only: export.pdb does not move, and the
//    baseline is left byte for byte.
// 8. Two rekordbox playlists, the save cancelled after the first: what
//    landed stands, and the record follows export.pdb's sequence.
// 9. A rekordbox playlist whose save leaves the record unreadable: the
//    save stands with a warning that the next sync compares with the older
//    record. Undo puts the record back byte for byte.
// 10. Whether the record is there cannot be told: warned, not written over.
// 11. A record nothing vouches for, and a save without Engine: it records
//    what it wrote and does not vouch for the rest.
// 12. A move in a playlist the player had reordered, over a record that is
//    not current (rekordbox exported since, #468): the record takes the
//    order the save left, though no cue, rating or sequence moved, or the
//    next Sync would put the old order over the player's.
// 13. A 48 kHz track the record does not have yet and the player has not
//    analysed: recorded with the cue both libraries have (#433).
// 14. Two rekordbox tracks whose names differ only in how an accent is
//    stored, Engine with the row of one, its values as that one's (#490):
//    the record takes neither in, and Sync does not take them for synced.
// 15. Cues at a fraction of a millisecond, as Engine has them: the analysis
//    file holds them without it, and the record made from that file still
//    knows them for Seabass's. An export that brings back the old places is
//    then asked about, never ticked (#560).

#include <QCoreApplication>

#include <cassert>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <memory>
#include <set>
#include <map>
#include <algorithm>

#include "domain/engine_update_planning.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "mp3_fixture.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "unread_engine_playlists_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::ValueOrigin;
namespace fs = std::filesystem;

namespace
{

struct Planted
{
    testing::EngineChangeStick stick;
    std::vector<domain::Track> tracks;
    std::string k1;
    std::string k2;
    std::string bytes;
};

Planted plantedStick(const fs::path &fixture, const std::string &name, std::uint64_t sequence)
{
    Planted p{testing::makeEngineChangeStick(fixture, name), {}, {}, {}, {}};
    testing::levelImportCounter(p.stick);
    p.tracks = testing::rekordboxTracks(p.stick, 2);
    p.k1 = testing::keyOf(p.stick, p.tracks[0]);
    p.k2 = testing::keyOf(p.stick, p.tracks[1]);
    // Each library its own rating for the first, another than the record's:
    // still to be synced, so no save takes it over.
    const bool rated = testing::sqlExec(p.stick.db, "UPDATE Track SET rating = 40 WHERE filename = '"
                                                        + pathToUtf8(pathFromUtf8(p.tracks[0].filePath).filename()) + "';");
    assert(rated);
    (void)rated;
    domain::RekordboxBaseline baseline;
    baseline.pdbSequence = sequence;
    baseline.engineUuid = "uuid-ledger";
    baseline.tracks = {testing::baselineRow(p.stick, p.tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                       testing::baselineRow(p.stick, p.tracks[1], std::nullopt, ValueOrigin::Rekordbox, 4000.0)};
    // The stick's other tracks as export.pdb has them, so that no save has
    // one to take in.
    const auto relative = [&](const std::string &path) {
        return baselineStickRelativePath(testing::stickRootOf(p.stick), path);
    };
    const auto all = domain::baselineFrom(
        infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(p.stick.pioneer)).readAll(), {}, 0, relative,
        [](const std::string &path) { return baselinePathKey(path); });
    for (const auto &row : all.tracks) {
        if (row.pathKey != p.k1 && row.pathKey != p.k2) {
            baseline.tracks.push_back(row);
        }
    }
    assert(baseline.tracks.size() > 2);
    testing::plantBaseline(p.stick, baseline);
    p.bytes = testing::fileBytes(testing::baselineFileOf(p.stick));
    return p;
}

// Restore Metadata's change for the second track: one pad and 4 stars
// back onto rekordbox (its analysis file, export.pdb and the OneLibrary
// row).
std::shared_ptr<PendingChange> restoreOntoRekordbox(const Planted &p)
{
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = p.tracks[1];
    proposal.cues = {CuePoint{CuePoint::Kind::Hot, 3, 3333.0, "", "restored"}};
    proposal.cuesOffered = true;
    proposal.rating = 4;
    proposal.ratingOffered = true;
    return std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"), p.stick.pioneerPath(),
                                                   QString::fromStdString(p.tracks[1].sourceId), proposal, 1);
}

// A rekordbox playlist whose apply asks for a cancel once it has landed,
// as the Cancel button between two changes does.
class CancelAfterPlaylist : public CreatePlaylistChange
{
public:
    using CreatePlaylistChange::CreatePlaylistChange;
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CreatePlaylistChange::apply(ctx);
        application::CancellationToken token = ctx.cancel();
        token.cancel();
        return outcome;
    }
};

// A rekordbox playlist whose apply leaves the stick's record unreadable
// once it has landed (a stick that went bad under the save).
class SpoilRecordPlaylist : public CreatePlaylistChange
{
public:
    SpoilRecordPlaylist(const QString &rekordbox, const QString &engine, fs::path record)
        : CreatePlaylistChange(rekordbox, engine, "Made in Seabass", QStringList{QStringLiteral("rekordbox")})
        , m_record(std::move(record))
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CreatePlaylistChange::apply(ctx);
        std::ofstream(m_record, std::ios::binary | std::ios::trunc) << "not a record";
        return outcome;
    }
    // It writes a file of the stick's own in apply, which a save of
    // playlist edits alone does not: its undo copy runs alongside the
    // changes and would copy the spoilt record. Declared as no playlist
    // edit, its undo copy is taken before apply.
    QString playlistEdited() const override { return {}; }

private:
    fs::path m_record;
};

// A rekordbox playlist that declares no backup, and after which the stick
// takes no note of a further one (a folder in its place).
class NoNoteAfterPlaylist : public CreatePlaylistChange
{
public:
    NoNoteAfterPlaylist(const QString &rekordbox, const QString &engine, fs::path note)
        : CreatePlaylistChange(rekordbox, engine, "Made in Seabass", QStringList{QStringLiteral("rekordbox")})
        , m_note(std::move(note))
    {
    }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CreatePlaylistChange::apply(ctx);
        std::error_code ec;
        fs::remove(m_note, ec);
        fs::create_directories(m_note / "in the way");
        return outcome;
    }

private:
    fs::path m_note;
};

void reportError(const SaveLoopResult &result, const char *what)
{
    if (!result.error.isEmpty()) {
        std::cerr << what << ": " << result.error.toStdString() << "\n";
    }
    if (!result.warning.isEmpty()) {
        std::cerr << what << " (warning): " << result.warning.toStdString() << "\n";
    }
}

// Writes `path` as UTF-16 over the path `was` of an export.pdb's one track
// row, in the row's own bytes. False where it does not fit, or where `was`
// is not there exactly once.
bool setPdbPath(std::string &pdb, const std::string &was, const std::u16string &path)
{
    const std::size_t at = pdb.find(was);
    if (at == std::string::npos || at < 4 || pdb.find(was, at + 1) != std::string::npos) {
        return false;
    }
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(pdb[i]); };
    // A short string's one byte of length, or a long one's four.
    const bool isShort = byte(at - 1) % 2 == 1;
    const std::size_t begin = isShort ? at - 1 : at - 4;
    const std::size_t size = isShort ? byte(at - 1) / 2u : byte(at - 3) + 256u * byte(at - 2);
    const std::size_t needed = 4 + 2 * path.size();
    if ((!isShort && byte(begin) != 0x40) || needed > size || size < was.size()) {
        return false;
    }
    std::string text{static_cast<char>(0x90), static_cast<char>(needed % 256), static_cast<char>(needed / 256), '\0'};
    for (const char16_t c : path) {
        text += static_cast<char>(c % 256);
        text += static_cast<char>(c / 256);
    }
    pdb.replace(begin, text.size(), text);
    return true;
}

// The second track as the planted baseline has it, untouched.
void secondTrackAsPlanted(const domain::RekordboxBaseline &b, const std::string &k2)
{
    const auto &row = *b.findTrack(k2);
    assert(!row.rating && row.ratingOrigin == ValueOrigin::Rekordbox);
    assert(row.cues.size() == 1 && row.cues[0].cue.positionMs == 4000.0 && row.cues[0].origin == ValueOrigin::Rekordbox);
}

// The second track after the restore: the restored pad and 4 stars, both
// Seabass's.
void secondTrackRestored(const domain::RekordboxBaseline &b, const std::string &k2)
{
    const auto &row = *b.findTrack(k2);
    assert(row.rating == 4 && row.ratingOrigin == ValueOrigin::Seabass);
    assert(row.cues.size() == 1 && row.cues[0].cue.hotCueNumber == 3 && row.cues[0].cue.positionMs == 3333.0
           && row.cues[0].origin == ValueOrigin::Seabass);
}

// The first track as planted: rated 1, one pad at 4000, rekordbox's.
void firstTrackAsPlanted(const domain::RekordboxBaseline &b, const std::string &k1)
{
    const auto &row = *b.findTrack(k1);
    assert(row.rating == 1 && row.ratingOrigin == ValueOrigin::Rekordbox);
    assert(row.cues.size() == 1 && row.cues[0].cue.positionMs == 4000.0 && row.cues[0].origin == ValueOrigin::Rekordbox);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: rekordbox_baseline_ledger_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "rekordbox_baseline_ledger_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    // 1. Sync onto rekordbox over a current baseline.
    {
        const Planted p = plantedStick(fixture, "ledger_sync", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::shared_ptr<PendingChange>(testing::syncOntoRekordbox(
                p.stick, p.tracks[0],
                {CuePoint{CuePoint::Kind::Hot, 1, 1234.0, "", ""}, CuePoint{CuePoint::Kind::Memory, 0, 800.0, "", ""}}))},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        assert(testing::pdbSequence(p.stick) == testing::FixtureSequence && "a cue write leaves export.pdb alone");
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == testing::FixtureSequence && b->engineUuid == "uuid-ledger");
        const auto &row = *b->findTrack(p.k1);
        assert(row.cues.size() == 2);
        assert(row.cues[0].cue.hotCueNumber == 1 && row.cues[0].cue.positionMs == 1234.0
               && row.cues[0].origin == ValueOrigin::Seabass);
        assert(row.cues[1].cue.kind == CuePoint::Kind::Memory && row.cues[1].cue.positionMs == 800.0
               && row.cues[1].origin == ValueOrigin::Seabass);
        assert(row.rating == 1 && row.ratingOrigin == ValueOrigin::Rekordbox && "no rating written, the old one stays");
        secondTrackAsPlanted(*b, p.k2);
        std::cout << "case 1 (Sync onto rekordbox: written cues of Seabass origin, sequence 15132) OK\n";
    }

    // 2. Restore Metadata onto rekordbox over a current baseline: the
    //    sequence advances to export.pdb's after the save; Undo puts the
    //    baseline back.
    {
        const Planted p = plantedStick(fixture, "ledger_current", testing::FixtureSequence);
        const std::string pdbBefore = testing::fileBytes(p.stick.pioneer / "rekordbox" / "export.pdb");
        const SaveLoopResult saved =
            testing::saveChanges({restoreOntoRekordbox(p)}, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        assert(testing::pdbSequence(p.stick) == 15133 && "the rating write stamps export.pdb one on");
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == 15133 && "current at save start: advanced");
        secondTrackRestored(*b, p.k2);
        firstTrackAsPlanted(*b, p.k1);

        const SaveLoopResult undone = testing::undoSave(saved, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "Undo restores the baseline");
        assert(testing::fileBytes(p.stick.pioneer / "rekordbox" / "export.pdb") == pdbBefore);
        std::cout << "case 2 (current baseline advances to 15133; Undo restores it byte for byte) OK\n";
    }

    // 3. The same save over a stale baseline: merged, not advanced.
    {
        const Planted p = plantedStick(fixture, "ledger_stale", 100);
        const SaveLoopResult saved =
            testing::saveChanges({restoreOntoRekordbox(p)}, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(testing::pdbSequence(p.stick) == 15133);
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == 100 && "not current at save start: the sequence stays");
        secondTrackRestored(*b, p.k2);
        firstTrackAsPlanted(*b, p.k1);
        std::cout << "case 3 (stale baseline: ledger merged, sequence left at 100) OK\n";
    }

    // 4. Engine writes only: the baseline is not touched.
    {
        const Planted p = plantedStick(fixture, "ledger_engine_only", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::shared_ptr<PendingChange>(testing::syncOntoEngine(p.stick))}, p.stick.pioneerPath(),
            p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes);
        std::cout << "case 4 (Engine-only save leaves the baseline byte for byte) OK\n";
    }

    // 5. A playlist made on the rekordbox side over a current baseline.
    {
        const Planted p = plantedStick(fixture, "ledger_playlist", testing::FixtureSequence);
        const std::string pdbBefore = testing::fileBytes(p.stick.pioneer / "rekordbox" / "export.pdb");
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        const auto after = testing::pdbSequence(p.stick);
        assert(after > testing::FixtureSequence && "the playlist write moves export.pdb's sequence");
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == after && "current at save start: the record follows export.pdb");
        assert(b->engineUuid == "uuid-ledger");
        firstTrackAsPlanted(*b, p.k1);
        secondTrackAsPlanted(*b, p.k2);

        const SaveLoopResult undone = testing::undoSave(saved, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "Undo restores the baseline");
        assert(testing::fileBytes(p.stick.pioneer / "rekordbox" / "export.pdb") == pdbBefore);
        std::cout << "case 5 (a playlist save moves a current record to export.pdb's sequence; Undo restores it) OK\n";
    }

    // 6. The same save over a stale baseline: left alone.
    {
        const Planted p = plantedStick(fixture, "ledger_playlist_stale", 100);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        assert(testing::pdbSequence(p.stick) > testing::FixtureSequence);
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "a stale record stays stale");
        std::cout << "case 6 (a playlist save leaves a stale record byte for byte) OK\n";
    }

    // 7. A playlist made in Engine only: export.pdb and the record stay.
    {
        const Planted p = plantedStick(fixture, "ledger_playlist_engine", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("engine")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        assert(testing::pdbSequence(p.stick) == testing::FixtureSequence);
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "nothing to follow");
        std::cout << "case 7 (an Engine-only playlist save leaves the record byte for byte) OK\n";
    }

    // 8. Cancelled after the first of two rekordbox playlists.
    {
        const Planted p = plantedStick(fixture, "ledger_playlist_cancel", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CancelAfterPlaylist>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                   QStringList{QStringLiteral("rekordbox")}),
             std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Never made",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(saved.cancelled && saved.appliedIds.size() == 1 && "the first landed, the second never ran");
        const auto after = testing::pdbSequence(p.stick);
        assert(after > testing::FixtureSequence);
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == after && "what landed stands, and the record follows it");
        firstTrackAsPlanted(*b, p.k1);
        secondTrackAsPlanted(*b, p.k2);
        std::cout << "case 8 (cancelled after the first playlist: the record follows what landed) OK\n";
    }

    // 9. The record unreadable after the save.
    {
        const Planted p = plantedStick(fixture, "ledger_playlist_spoilt", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<SpoilRecordPlaylist>(p.stick.pioneerPath(), p.stick.enginePath(),
                                                   testing::baselineFileOf(p.stick))},
            p.stick.pioneerPath(), p.stick.enginePath());
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && "the save stands");
        std::cout << "  warning: " << saved.warning.toStdString() << "\n";
        assert(saved.warning.contains(QStringLiteral("could not be moved on with this save")));
        assert(saved.warning.contains(QStringLiteral("Sync after Rekordbox Export compares with the older record")));
        assert(!saved.warning.contains(QStringLiteral("cue, rating and comment")));

        const SaveLoopResult undone = testing::undoSave(saved, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        // The playlist change declares backups, so the record was backed up
        // up front, before the change spoilt it: Undo puts it back.
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "Undo restores the record");
        std::cout << "case 9 (record unreadable after a playlist save: warned, Undo restores it) OK\n";
    }

#ifndef _WIN32
    // 10. Whether the record is there cannot be told (a link that loops):
    //     not taken for no record. The save that moves export.pdb says the
    //     record could not be moved on, and writes nothing over it.
    {
        const Planted p = plantedStick(fixture, "ledger_record_unlookable", testing::FixtureSequence);
        const fs::path record = testing::baselineFileOf(p.stick);
        fs::remove(record);
        fs::create_symlink(record.filename(), record);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        std::cout << "  warning: " << saved.warning.toStdString() << "\n";
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && "the save stands");
        assert(saved.warning.contains(QStringLiteral("could not be moved on with this save")));
        assert(fs::is_symlink(record) && "nothing written over it");
        fs::remove(record);
        std::cout << "case 10 (a record that cannot be looked at: warned, not written over) OK\n";
    }
#endif

    // 10b. The record's own backup comes after the commit, and the stick
    //      does not take the note of it: the save has landed and says so,
    //      with a warning; the record stays as it was (#589).
    {
        const Planted p = plantedStick(fixture, "ledger_no_note", testing::FixtureSequence);
        const fs::path note = infrastructure::backup::interruptedSaveNote(
            pathToUtf8(pathFromUtf8(testing::stickRootOf(p.stick)) / "Seabass" / "backups"));
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<NoNoteAfterPlaylist>(p.stick.pioneerPath(), p.stick.enginePath(), note)},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        std::cout << "  warning: " << saved.warning.toStdString() << "\n";
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && "the save stands");
        assert(testing::pdbSequence(p.stick) > testing::FixtureSequence && "it moved export.pdb");
        assert(saved.warning.contains(QStringLiteral("could not be moved on with this save")));
        assert(!saved.warning.contains(QStringLiteral("did not go on")));
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "the record is as it was");
        fs::remove_all(note);
        std::cout << "case 10b (no note for the record's own backup: warned, the save stands) OK\n";
    }

    // 11. A record nothing vouches for (no log), and a save without Engine,
    //     which cannot compare the two: it records what it wrote and does
    //     not vouch for the rest.
    {
        const Planted p = plantedStick(fixture, "ledger_unknown_no_engine", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges({restoreOntoRekordbox(p)}, p.stick.pioneerPath(), QString());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == 15133);
        secondTrackRestored(*b, p.k2);
        assert(b->authorUnknown && "still not known who changed what");
        assert(!infrastructure::local::rekordboxBaselineInStep(pathFromUtf8(testing::stickRootOf(p.stick))));
        std::cout << "case 11 (a record in doubt stays so after a save without Engine) OK\n";
    }

    // 12. Seabass's own move over the player's order, the record not current.
    {
        // A list Seabass made in both, four tracks, over a current record.
        const Planted p = plantedStick(fixture, "ledger_own_move_open", testing::FixtureSequence);
        const std::string pioneer = pathToUtf8(p.stick.pioneer);
        const std::string engine = p.stick.engineUtf8();
        const QStringList both{QStringLiteral("rekordbox"), QStringLiteral("engine")};
        const std::string path = "Own Moves";
        const auto four = testing::rekordboxTracks(p.stick, 4);
        const auto lower = [](std::string text) {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        };
        std::map<std::string, std::int64_t> engineIdOfName;
        for (const auto &track : infrastructure::engine::LibdjinteropEngineReader(engine).readTracks()) {
            engineIdOfName[lower(pathToUtf8(pathFromUtf8(track.filePath).filename()))] = std::stoll(track.sourceId);
        }
        std::vector<std::int64_t> engineOrder;
        for (const auto &track : four) {
            engineOrder.push_back(engineIdOfName.at(lower(pathToUtf8(pathFromUtf8(track.filePath).filename()))));
        }
        // The fixture's Engine rows name their files "Contents/...", which
        // is not where they lie seen from Engine's folder: the four get the
        // path Engine writes, "../Contents/...", so the save finds them.
        for (std::size_t i = 0; i < four.size(); ++i) {
            const std::string name = pathToUtf8(pathFromUtf8(four[i].filePath).filename());
            const bool fixed = testing::sqlExec(p.stick.db, "UPDATE Track SET path = '../Contents/" + name
                                                                                   + "' WHERE id = " + std::to_string(engineOrder[i]));
            assert(fixed);
            (void)fixed;
        }
        const SaveLoopResult createSaved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), path, both)}, p.stick.pioneerPath(),
            p.stick.enginePath());
        reportError(createSaved, "making the list");
        assert(createSaved.error.isEmpty());
        std::vector<std::shared_ptr<PendingChange>> made;
        for (const auto &track : four) {
            made.push_back(std::make_shared<AddToPlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), path, track.filePath,
                                                                 QString::fromStdString(track.title), both));
        }
        const SaveLoopResult madeSaved = testing::saveChanges(made, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(madeSaved, "filling the list");
        assert(madeSaved.error.isEmpty() && madeSaved.appliedIds.size() == made.size());
        // Then rekordbox exports: the record, with the list as both have
        // it, is no longer current.
        const auto relative = [&](const std::string &path) {
            return baselineStickRelativePath(testing::stickRootOf(p.stick), path);
        };
        auto record = *testing::readBaseline(p.stick);
        record.playlists = domain::baselineFrom(infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks(),
                                                infrastructure::local::readEngineUpdateStickFacts(pioneer, engine).rekordboxPlaylists,
                                                100, relative, [](const std::string &path) { return baselinePathKey(path); })
                               .playlists;
        record.pdbSequence = 100;
        testing::plantBaseline(p.stick, record);
        const domain::BaselinePlaylist *list = nullptr;
        for (const auto &playlist : record.playlists) {
            if (playlist.path == path) {
                list = &playlist;
            }
        }
        std::vector<std::string> members;
        for (const auto &track : four) {
            members.push_back(testing::keyOf(p.stick, track));
        }
        assert(list && list->members == members && "the record holds the list as Seabass made it");
        assert(infrastructure::engine::engineTrackIdsInPlaylist(engine, path) == engineOrder);
        const std::size_t n = members.size();
        // The player reorders it: A B C D ... becomes C A B D ...
        std::vector<std::int64_t> played = engineOrder;
        std::rotate(played.begin(), played.begin() + 2, played.begin() + 3);
        const bool reordered = infrastructure::engine::moveInEnginePlaylist(engine, path, engineOrder[2], std::nullopt);
        assert(reordered && infrastructure::engine::engineTrackIdsInPlaylist(engine, path) == played);
        (void)reordered;
        // Seabass moves A to the end in both: rekordbox B C D ... A, Engine
        // C B D ... A, A beside D in both.
        const domain::Track &moved = four[0];
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<MoveInPlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), path, moved.filePath,
                                                    QString::fromStdString(moved.title), static_cast<int>(n - 1), both)},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
        std::vector<std::int64_t> wantEngine = played;
        wantEngine.erase(std::find(wantEngine.begin(), wantEngine.end(), engineOrder[0]));
        wantEngine.push_back(engineOrder[0]);
        assert(infrastructure::engine::engineTrackIdsInPlaylist(engine, path) == wantEngine);
        std::vector<std::string> want(members.begin() + 1, members.end());
        want.push_back(members[0]);
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->pdbSequence == 100 && "the record stays behind rekordbox's export");
        const domain::BaselinePlaylist *after = nullptr;
        for (const auto &playlist : b->playlists) {
            if (playlist.path == path) {
                after = &playlist;
            }
        }
        assert(after);
        if (after->members != want) {
            std::cerr << "  the record's order:";
            for (const auto &key : after->members) {
                std::cerr << " " << (std::find(members.begin(), members.end(), key) - members.begin());
            }
            std::cerr << "\n";
        }
        assert(after->members == want && "the record takes the order Seabass's move left");
        std::cout << "case 12 (Seabass's move over the player's order is recorded over a record not current) OK\n";
    }

    // 15. A pad and a loop between two milliseconds, saved onto rekordbox,
    //     recorded, recorded again from what the file holds, and then an
    //     export with the places from before.
    {
        const Planted p = plantedStick(fixture, "ledger_fraction", testing::FixtureSequence);
        CuePoint loop{CuePoint::Kind::Hot, 2, 20000.98, "", ""};
        loop.isLoop = true;
        loop.loopEndMs = 24000.97;
        const std::vector<CuePoint> placed{CuePoint{CuePoint::Kind::Hot, 1, 12630.98, "", ""}, loop};
        const SaveLoopResult saved = testing::saveChanges(
            {std::shared_ptr<PendingChange>(testing::syncOntoRekordbox(p.stick, p.tracks[0], placed))},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);

        // Track 1 alone, on both sides: Engine with the cues as they were
        // sent, rekordbox with what its file holds.
        const std::vector<domain::Track> now = testing::rekordboxTracks(p.stick, 1);
        assert(now[0].sourceId == p.tracks[0].sourceId && now[0].cues.size() == 2);
        for (const auto &cue : now[0].cues) {
            assert(cue.positionMs == (cue.hotCueNumber == 1 ? 12630.0 : 20000.0));
            assert(!cue.isLoop || cue.loopEndMs == 24000.0);
        }
        domain::EngineUpdateInput in;
        in.rekordbox = now;
        in.rekordbox[0].playlists.clear();
        in.engine = in.rekordbox;
        in.engine[0].format = "engine";
        in.engine[0].sourceId = "e1";
        in.engine[0].cues = placed;
        in.currentSequence = testing::FixtureSequence;
        in.enginePdbImportKey = {{"e1", 14204}};
        in.stickRelativeOf = [&](const std::string &path) {
            return baselineStickRelativePath(testing::stickRootOf(p.stick), path);
        };
        in.pathKeyOf = [](const std::string &path) { return baselinePathKey(path); };

        const auto next = [&](const domain::RekordboxBaseline &record, const std::vector<domain::Track> &rekordbox) {
            return domain::nextBaseline(&record, rekordbox, {}, testing::FixtureSequence, {}, {}, {}, in.stickRelativeOf,
                                        in.pathKeyOf);
        };
        // Twice, each through the file: neither the record with the
        // fraction nor the one without it loses who wrote the cues.
        for (int round = 1; round <= 2; ++round) {
            const auto record = testing::readBaseline(p.stick);
            assert(record);
            testing::plantBaseline(p.stick, next(*record, in.rekordbox));
        }
        const auto record = testing::readBaseline(p.stick);
        const domain::BaselineTrack *row = record ? record->findTrack(p.k1) : nullptr;
        assert(row && row->cues.size() == 2);
        int failed = 0;
        for (const auto &cue : row->cues) {
            if (cue.origin != ValueOrigin::Seabass) {
                std::cerr << "FAIL #560: the next record forgot that Seabass wrote pad " << cue.cue.hotCueNumber << "\n";
                ++failed;
            }
        }
        // A millisecond on is another place, and nobody knows who set it.
        std::vector<domain::Track> moved = in.rekordbox;
        for (auto &cue : moved[0].cues) {
            (cue.isLoop ? cue.loopEndMs : cue.positionMs) += 1.0;
        }
        const domain::RekordboxBaseline movedOn = next(*record, moved);
        for (const auto &cue : movedOn.findTrack(p.k1)->cues) {
            if (cue.origin != ValueOrigin::Unknown) {
                std::cerr << "FAIL #560: pad " << cue.cue.hotCueNumber << ", moved in rekordbox, is taken for Seabass's\n";
                ++failed;
            }
        }

        in.baseline = record;
        for (auto &cue : in.rekordbox[0].cues) {
            cue.positionMs -= 5000.0;
            cue.loopEndMs -= cue.isLoop ? 5000.0 : 0.0;
        }
        const domain::EngineUpdateProposal proposal = domain::EngineUpdatePlanner::plan(in);
        std::set<std::string> asked;
        for (const auto &conflict : proposal.conflicts) {
            // One question for the track's cues, with an item for each.
            for (const auto &item : conflict.header.cueItems) {
                if (!conflict.header.checkedByDefault) {
                    asked.insert(item.key);
                }
            }
        }
        if (!proposal.cuesToEngine.empty() || !asked.contains("cue:hot:1:" + p.k1)
            || !asked.contains("cue:hot:2:" + p.k1)) {
            std::cerr << "FAIL #560: an export with the old places: " << proposal.cuesToEngine.size()
                      << " writes of cues to Engine, " << asked.size() << " cues asked about\n";
            ++failed;
        }
        if (failed != 0) {
            return 1;
        }
        std::cout << "case 15 (cues between two milliseconds stay Seabass's, their old places are asked about) OK\n";
    }

#ifdef SEABASS_HAVE_TAGLIB
    // 13. A track the record does not have yet, a 48 kHz file the player has
    //     not analysed: Engine's row holds its cue at the file's rate and no
    //     rate. Both libraries have the same cue, so it goes in (#433).
    {
        const Planted p = plantedStick(fixture, "ledger_unanalysed_48k", testing::FixtureSequence);
        const std::string name = pathToUtf8(pathFromUtf8(p.tracks[1].filePath).filename());
        const std::vector<CuePoint> pad{CuePoint{CuePoint::Kind::Hot, 1, 60000.0, "", ""}};
        const SaveLoopResult synced = testing::saveChanges(
            {std::shared_ptr<PendingChange>(testing::syncOntoRekordbox(p.stick, p.tracks[1], pad))}, p.stick.pioneerPath(),
            p.stick.enginePath());
        assert(synced.error.isEmpty());
        test_fixture::mp3::writeMp3(p.stick.root / "Contents" / pathFromUtf8(name), 10, true, 48000);
        const auto ids = testing::sqlRows(p.stick.db, "SELECT id FROM Track WHERE filename = '" + name + "';");
        assert(ids.size() == 1);
        const std::string id = ids[0][0];
        // Its rating and comment as rekordbox has them: settled.
        const bool set = testing::sqlExec(p.stick.db, "UPDATE Track SET path = '../Contents/" + name + "', rating = "
                                                          + std::to_string(p.tracks[1].rating.value_or(0) * 20) + ", comment = '"
                                                          + p.tracks[1].comment + "' WHERE id = " + id + ";"
                                                          + "UPDATE PerformanceData SET trackData = NULL WHERE trackId = " + id + ";");
        assert(set);
        (void)set;
        infrastructure::engine::LibdjinteropEngineCueWriter(p.stick.engineUtf8()).writeHotCuesAtSampleRate(id, pad, 48000.0);
        auto record = *testing::readBaseline(p.stick);
        std::erase_if(record.tracks, [&](const domain::BaselineTrack &row) { return row.pathKey == p.k2; });
        testing::plantBaseline(p.stick, record);

        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        const auto b = testing::readBaseline(p.stick);
        const domain::BaselineTrack *row = b ? b->findTrack(p.k2) : nullptr;
        if (!row || row->cues.size() != 1 || std::abs(row->cues[0].cue.positionMs - 60000.0) > 1.0) {
            std::cerr << "FAIL: a new 48 kHz track went into the record "
                      << (row ? "with " + std::to_string(row->cues.size()) + " cues" : std::string("not at all")) << "\n";
            return 1;
        }
        std::cout << "case 13 (a new 48 kHz track with no rate in Engine is recorded with its cue) OK\n";
    }

    // 14. Two rekordbox tracks one but for an accent's spelling, new to the
    //     record; Engine's row agrees with the first in rating and comment.
    {
        const Planted p = plantedStick(fixture, "ledger_twins", testing::FixtureSequence);
        const auto readTracks = [&] {
            return infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(p.stick.pioneer)).readAll();
        };
        const std::string root = testing::stickRootOf(p.stick);
        const std::string pdb = testing::fileBytes(p.stick.pioneer / "rekordbox" / "export.pdb");
        std::string renamed = pdb;
        std::vector<domain::Track> twins;
        for (const auto &t : readTracks()) {
            const std::string key = testing::keyOf(p.stick, t);
            if (key != p.k1 && key != p.k2
                && setPdbPath(renamed, "/" + baselineStickRelativePath(root, t.filePath),
                              twins.empty() ? u"/Contents/Twin\u00e9.mp3" : u"/Contents/Twine\u0301.mp3")) {
                twins.push_back(t);
                if (twins.size() == 2) {
                    break;
                }
            }
        }
        assert(twins.size() == 2 && renamed.size() == pdb.size());
        std::ofstream(p.stick.pioneer / "rekordbox" / "export.pdb", std::ios::binary) << renamed;
        const std::string firstKey = testing::keyOf(p.stick, twins[0]);
        const std::string secondKey = testing::keyOf(p.stick, twins[1]);
        const auto ids = testing::sqlRows(p.stick.db, "SELECT id FROM Track WHERE filename = '"
                                                          + pathToUtf8(pathFromUtf8(twins[0].filePath).filename()) + "';");
        assert(ids.size() == 1);
        const bool set = testing::sqlExec(p.stick.db, "UPDATE Track SET path = '../Contents/Twin\u00e9.mp3', filename = "
                                                      "'Twin\u00e9.mp3', rating = "
                                                          + std::to_string(twins[0].rating.value_or(0) * 20) + ", comment = '"
                                                          + twins[0].comment + "' WHERE id = " + ids[0][0] + ";");
        assert(set);
        (void)set;
        std::string twinKey;
        int listed = 0;
        for (const auto &track : readTracks()) {
            if (track.sourceId == twins[0].sourceId || track.sourceId == twins[1].sourceId) {
                assert(twinKey.empty() || twinKey == testing::keyOf(p.stick, track));
                twinKey = testing::keyOf(p.stick, track);
                std::cout << "  twin: " << track.filePath << "\n";
                ++listed;
            }
        }
        assert(listed == 2 && twinKey != firstKey && twinKey != secondKey);
        auto record = *testing::readBaseline(p.stick);
        record.pdbSequence = testing::pdbSequence(p.stick);
        std::erase_if(record.tracks, [&](const domain::BaselineTrack &row) {
            return row.pathKey == firstKey || row.pathKey == secondKey;
        });
        testing::plantBaseline(p.stick, record);

        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
        const auto b = testing::readBaseline(p.stick);
        assert(b && b->findTrack(p.k1));
        if (b->findTrack(twinKey)) {
            std::cerr << "FAIL: the record took one of two rekordbox tracks for Engine's (#490)\n";
            return 1;
        }
        std::cout << "case 14 (two rekordbox tracks only an accent tells apart: the record takes neither) OK\n";
    }
#endif

    // The songs in Engine's playlists do not read when the save looks.
    {
        const Planted p = plantedStick(fixture, "ledger_engine_playlists_unread", testing::FixtureSequence);
        const std::string engine = p.stick.engineUtf8();
        const std::string pioneer = pathToUtf8(p.stick.pioneer);
        const std::string path = "Taken Out";
        const std::string name = pathToUtf8(pathFromUtf8(p.tracks[1].filePath).filename());
        const bool fixed = testing::sqlExec(p.stick.db, "UPDATE Track SET path = '../Contents/" + name + "' WHERE filename = '"
                                                            + name + "';");
        assert(fixed);
        (void)fixed;
        const auto ids = testing::sqlRows(p.stick.db, "SELECT id FROM Track WHERE filename = '" + name + "';");
        assert(ids.size() == 1);
        const SaveLoopResult made = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), path,
                                                    QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(made, "making the list");
        assert(made.error.isEmpty());
        // Recorded with the track, which Engine still has there and
        // rekordbox took out.
        const bool added = infrastructure::engine::addToEnginePlaylist(engine, path, std::stoll(ids[0][0]));
        assert(added);
        (void)added;
        auto record = *testing::readBaseline(p.stick);
        record.playlists = domain::baselineFrom({}, infrastructure::local::readEngineUpdateStickFacts(pioneer, engine).rekordboxPlaylists,
                                                0, [](const std::string &) { return std::string(); },
                                                [](const std::string &) { return std::string(); })
                               .playlists;
        for (auto &playlist : record.playlists) {
            if (playlist.path == path) {
                playlist.members = {p.k2};
            }
        }
        record.pdbSequence = testing::pdbSequence(p.stick);
        testing::plantBaseline(p.stick, record);

        const testing::UnreadEnginePlaylists damage(p.stick.db);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(p.stick.pioneerPath(), p.stick.enginePath(), "Made in Seabass",
                                                    QStringList{QStringLiteral("rekordbox")})},
            p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
        const auto b = testing::readBaseline(p.stick);
        const auto after = b ? std::find_if(b->playlists.begin(), b->playlists.end(),
                                            [&](const domain::BaselinePlaylist &playlist) { return playlist.path == path; })
                             : std::vector<domain::BaselinePlaylist>::const_iterator();
        if (!b || after == b->playlists.end() || after->members != std::vector<std::string>{p.k2}) {
            std::cerr << "FAIL: a song Engine may still have went out of the record\n";
            return 1;
        }
        std::cout << "case (Engine's playlists do not read: the record keeps what it has) OK\n";
    }

    std::cout << "rekordbox_baseline_ledger_test: all passed\n";
    return 0;
}
