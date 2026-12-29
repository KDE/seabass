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
// 5. A comment edited in the track details (#108): the record holds the
//    comment written and the mark that Seabass wrote it
//    (seabassCommentMarker), so Sync after Rekordbox Export asks when an
//    export brings rekordbox's old one back. The rating and the cues are
//    left as they were.
// 5b. The mark of a genre Seabass wrote (#370) is carried by a save that
//    did not offer its track while rekordbox holds that genre exactly.
// 6. A playlist made on the rekordbox side over a current baseline
//    (#404): no cue, rating or comment written, but export.pdb's sequence
//    moves, and the baseline follows it, or the record is behind
//    after Seabass's own save. The tracks are left as they were.
//    Undo puts the baseline back byte for byte.
// 7. The same save over a stale baseline: the file is left byte for byte.
// 8. A playlist made in Engine only: export.pdb does not move, and the
//    baseline is left byte for byte.
// 9. Two rekordbox playlists, the save cancelled after the first: what
//    landed stands, and the record follows export.pdb's sequence.
// 10. A rekordbox playlist whose save leaves the record unreadable: the
//    save stands with a warning that the next sync compares with the older
//    record. Undo puts the record back byte for byte.
// 11. Whether the record is there cannot be told: warned, not written over.
// 12. Engine's database unreadable when the save looks at the import level:
//    warned, the save stands.
// 13. export.pdb unreadable then, after an Engine-only save: warned without
//    claiming that export.pdb changed.
// 14. A record nothing vouches for and a save without Engine: it records
//    what it wrote and does not vouch for the rest.
// 15. A move in a playlist the player had reordered, over a record that is
//    not current (rekordbox exported since, #468): the record takes the
//    order the save left, though no cue, rating or sequence moved, or the
//    next Sync would put the old order over the player's.
// 16. A 48 kHz track the record does not have yet and the player has not
//    analysed: recorded with the cue both libraries have (#433).
// 17. The songs in Engine's playlists cannot be read when the save looks
//    (#643): the record keeps its playlists. Taken for empty, a song that
//    rekordbox alone took out would be recorded as taken out in both.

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

#include "domain/metadata_restore.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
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

// A rekordbox playlist whose apply damages Engine's m.db once it has
// landed: the save's look at the import level afterwards cannot read it.
class SpoilEnginePlaylist : public CreatePlaylistChange
{
public:
    SpoilEnginePlaylist(const QString &rekordbox, const QString &engine, fs::path db)
        : CreatePlaylistChange(rekordbox, engine, "Made in Seabass", QStringList{QStringLiteral("rekordbox")})
        , m_db(std::move(db))
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CreatePlaylistChange::apply(ctx);
        std::ofstream(m_db, std::ios::binary | std::ios::trunc) << std::string(4096, 'x');
        return outcome;
    }
    QString playlistEdited() const override { return {}; }

private:
    fs::path m_db;
};

// An Engine-only playlist that leaves a folder in export.pdb's place once
// it has landed: the import level cannot be read, and this save never
// touched export.pdb.
class SpoilPdbEnginePlaylist : public CreatePlaylistChange
{
public:
    SpoilPdbEnginePlaylist(const QString &rekordbox, const QString &engine)
        : CreatePlaylistChange(rekordbox, engine, "Made in Seabass", QStringList{QStringLiteral("engine")})
        , m_pdb(pathFromQString(rekordbox) / "rekordbox" / "export.pdb")
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CreatePlaylistChange::apply(ctx);
        fs::remove(m_pdb);
        fs::create_directory(m_pdb);
        return outcome;
    }
    QString playlistEdited() const override { return {}; }

private:
    fs::path m_pdb;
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

    // 5. A comment edited in the track details.
    {
        const Planted p = plantedStick(fixture, "ledger_comment", testing::FixtureSequence);
        const std::string file = p.tracks[0].filePath;
        const std::string text = "noted in Seabass";
        auto change = std::make_shared<TrackFieldEditChange>(
            p.stick.pioneerPath(), p.stick.enginePath(), file, "T",
            TrackFieldValue{TrackField::Comment, std::nullopt, text},
            findTrackRows(p.stick.pioneerPath(), p.stick.enginePath(), file));
        const SaveLoopResult saved = testing::saveChanges({change}, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.appliedIds.size() == 1);
        const auto b = testing::readBaseline(p.stick);
        assert(b);
        const auto &row = *b->findTrack(p.k1);
        assert(row.comment == text && "the comment written is the recorded one");
        const auto mark = b->declined.find("comment:" + p.k1);
        assert(mark != b->declined.end() && mark->second == domain::seabassCommentMarker(text)
               && "and the record says Seabass wrote it");
        assert(row.rating == 1 && row.ratingOrigin == ValueOrigin::Rekordbox && "the rating left as it was");
        assert(row.cues.size() == 1 && row.cues[0].origin == ValueOrigin::Rekordbox && "the cues too");
        assert(!b->declined.count("comment:" + p.k2) && "no mark for a track not edited");
        secondTrackAsPlanted(*b, p.k2);
        std::cout << "case 5 (a comment edit is recorded with Seabass's mark) OK\n";
    }

    // 5b. The mark of a genre Seabass wrote (#370) is carried by a save
    //     that did not offer its track while rekordbox still holds the
    //     genre it stands for, exactly, and read; not once rekordbox holds
    //     another, nor where its genre could not be read. A genre's
    //     ordinary decline is left to nextBaseline, as before.
    {
        const std::string stick = "/media/STICK";
        const auto track = [&](const std::string &name, const std::string &genre, bool unread = false) {
            domain::Track t;
            t.filePath = stick + "/Contents/" + name;
            t.genre = genre;
            t.genreUnread = unread;
            return t;
        };
        const std::vector<domain::Track> rekordbox = {track("a.mp3", "Deep House"), track("b.mp3", "Techno"),
                                                      track("c.mp3", "house"), track("d.mp3", "", true)};
        domain::RekordboxBaseline record;
        const auto key = [](const std::string &name) { return domain::genreItemKey("contents/" + name); };
        record.declined = {{key("a.mp3"), domain::seabassGenreMarker("Deep House")},
                           {key("b.mp3"), domain::seabassGenreMarker("Disco")},
                           {key("c.mp3"), domain::seabassGenreMarker("House")},
                           {key("d.mp3"), domain::seabassGenreMarker("")},
                           {key("e.mp3"), domain::seabassGenreMarker("Gone")},
                           {domain::genreItemKey("contents/a.mp3x"), "genre:techno"}};
        std::map<std::string, std::string> declined;
        carryRememberedAnswers(stick, rekordbox, &record, {}, declined);
        assert(declined.size() == 1 && declined.count(key("a.mp3"))
               && declined.at(key("a.mp3")) == domain::seabassGenreMarker("Deep House")
               && "only the mark of the genre rekordbox still holds, spelled the same, is carried");
        std::map<std::string, std::string> answered = {{key("a.mp3"), "genre:house"}};
        carryRememberedAnswers(stick, rekordbox, &record, {}, answered);
        assert(answered.at(key("a.mp3")) == "genre:house" && "an answer this save gave stays");
        std::map<std::string, std::string> applied;
        carryRememberedAnswers(stick, rekordbox, &record, {key("a.mp3")}, applied);
        assert(applied.empty() && "nor over an item this save applied");
        std::cout << "case 5b (a genre's mark is carried while rekordbox holds the genre written) OK\n";
    }

    // 6. A playlist made on the rekordbox side over a current baseline.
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
        std::cout << "case 6 (a playlist save moves a current record to export.pdb's sequence; Undo restores it) OK\n";
    }

    // 7. The same save over a stale baseline: left alone.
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
        std::cout << "case 7 (a playlist save leaves a stale record byte for byte) OK\n";
    }

    // 8. A playlist made in Engine only: export.pdb and the record stay.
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
        std::cout << "case 8 (an Engine-only playlist save leaves the record byte for byte) OK\n";
    }

    // 9. Cancelled after the first of two rekordbox playlists.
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
        std::cout << "case 9 (cancelled after the first playlist: the record follows what landed) OK\n";
    }

    // 10. The record unreadable after the save.
    {
        const Planted p = plantedStick(fixture, "ledger_playlist_spoilt", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<SpoilRecordPlaylist>(p.stick.pioneerPath(), p.stick.enginePath(),
                                                   testing::baselineFileOf(p.stick))},
            p.stick.pioneerPath(), p.stick.enginePath());
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && "the save stands");
        std::cout << "  warning: " << saved.warning.toStdString() << "\n";
        assert(saved.warning.contains(QStringLiteral("could not be moved on with this save")));
        assert(saved.warning.contains(QStringLiteral("Sync after rekordbox Export compares with the older record")));
        assert(!saved.warning.contains(QStringLiteral("cue, rating and comment")));

        const SaveLoopResult undone = testing::undoSave(saved, p.stick.pioneerPath(), p.stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        // The playlist change declares backups, so the record was backed up
        // up front, before the change spoilt it: Undo puts it back.
        assert(testing::fileBytes(testing::baselineFileOf(p.stick)) == p.bytes && "Undo restores the record");
        std::cout << "case 10 (record unreadable after a playlist save: warned, Undo restores it) OK\n";
    }

#ifndef _WIN32
    // 11. Whether the record is there cannot be told (a link that loops):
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
        std::cout << "case 11 (a record that cannot be looked at: warned, not written over) OK\n";
    }
#endif

    // 12. Engine's m.db cannot be read when the save looks at the import
    //     level after export.pdb moved: said, the save stands.
    {
        const Planted p = plantedStick(fixture, "ledger_engine_unreadable", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<SpoilEnginePlaylist>(p.stick.pioneerPath(), p.stick.enginePath(), pathFromUtf8(p.stick.db))},
            p.stick.pioneerPath(), p.stick.enginePath());
        std::cout << "  error: " << saved.error.toStdString() << "\n  warning: " << saved.warning.toStdString() << "\n";
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && "the save stands");
        assert(saved.warning.contains(QStringLiteral("could not check whether Engine and the rekordbox library still match")));
        std::cout << "case 12 (Engine unreadable at the import-level look: warned, the save stands) OK\n";
    }

    // 13. An Engine-only save on a stick whose export.pdb cannot be read
    //     afterwards: said without claiming that export.pdb changed.
    {
        const Planted p = plantedStick(fixture, "ledger_pdb_unreadable", testing::FixtureSequence);
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<SpoilPdbEnginePlaylist>(p.stick.pioneerPath(), p.stick.enginePath())},
            p.stick.pioneerPath(), p.stick.enginePath());
        std::cout << "  error: " << saved.error.toStdString() << "\n  warning: " << saved.warning.toStdString() << "\n";
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && "the save stands");
        assert(saved.warning.contains(QStringLiteral("could not check whether Engine and the rekordbox library still match")));
        assert(!saved.warning.contains(QStringLiteral("export.pdb changed")));
        std::cout << "case 13 (export.pdb unreadable after an Engine-only save: warned, no change claimed) OK\n";
    }

    // 14. A record nothing vouches for (no log), and a save without Engine,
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
        std::cout << "case 14 (a record in doubt stays so after a save without Engine) OK\n";
    }

    // 15. Seabass's own move over the player's order, the record not current.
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
        for (const auto &[id, trackPath] : infrastructure::engine::engineTrackPaths(engine)) {
            engineIdOfName[lower(pathToUtf8(pathFromUtf8(trackPath).filename()))] = id;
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
        const auto engineIds = infrastructure::engine::enginePlaylistIdsAtPath(engine, path);
        assert(engineIds.size() == 1);
        const std::int64_t engineList = engineIds[0];
        assert(infrastructure::engine::engineTrackIdsInPlaylistById(engine, engineList) == engineOrder);
        const std::size_t n = members.size();
        // The player reorders it: A B C D ... becomes C A B D ...
        std::vector<std::int64_t> played = engineOrder;
        std::rotate(played.begin(), played.begin() + 2, played.begin() + 3);
        const bool reordered = infrastructure::engine::reorderEnginePlaylistById(engine, engineList, played);
        assert(reordered);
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
        assert(infrastructure::engine::engineTrackIdsInPlaylistById(engine, engineList) == wantEngine);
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
        std::cout << "case 15 (Seabass's move over the player's order is recorded over a record not current) OK\n";
    }

    // 17. The songs in Engine's playlists do not read when the save looks.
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
        const auto lists = infrastructure::engine::enginePlaylistIdsAtPath(engine, path);
        assert(lists.size() == 1);
        const bool added = infrastructure::engine::addToEnginePlaylistById(engine, lists[0], std::stoll(ids[0][0]));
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
        std::cout << "case 17 (Engine's playlists do not read: the record keeps what it has) OK\n";
    }

#ifdef SEABASS_HAVE_TAGLIB
    // 16. A track the record does not have yet, a 48 kHz file the player has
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
        std::cout << "case 16 (a new 48 kHz track with no rate in Engine is recorded with its cue) OK\n";
    }
#endif

    std::cout << "rekordbox_baseline_ledger_test: all passed\n";
    return 0;
}
