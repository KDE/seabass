// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Bug #424: a change is staged from the stick's rows as read. The stick is
// pulled, a DJ player sets a hot cue on that track, the stick comes back, and
// then Save runs. The change must not write its old cue rows over the
// player's new cue without saying so.
//
// Every case does the same four steps: stage the change from the rows read
// now, let the "player" add a new hot cue on a pad the track does not use,
// save, read the target back. The right behaviour is that the player's cue is
// still there, or that the save names the track in a summary note and wrote
// nothing over it. On code without the check this test fails.
//
// Cases (argv[1]):
//   copies     Duplicate Copies (CopyCuesChange), rekordbox
//   cleanup    Clean Up duplicates (CleanupGroupChange), rekordbox
//   metadata   Restore Metadata (RestoreMetadataChange), rekordbox
//   control    Restore Metadata with nothing changed on the stick: it writes
//   rating     Restore Metadata of a rating the player changed (pdb byte)
//   samesave   two changes on one track in one save: both write
//   unreadable a track whose analysis file cannot be read again: left alone
//   looped     its analysis files are links to themselves: the save stops
//              with an error, writes nothing and does not throw
//   twin       Clean Up whose doomed twin got a cue: the group is left alone
//   consistency Library Consistency's repair (RepairIssueChange), rekordbox
//   untouched  copies, cleanup and consistency with nobody touching the
//              stick: each writes, none is left alone
//   exportsync Sync after Rekordbox Export, driven through
//              RekordboxExportSyncController on the anonymized_library stick
//              (argv[2] is that fixture folder); the player writes Engine.
//   exportall  the same stick, every proposed cue change staged and nobody
//              touching the stick: none is left alone (no false "changed")

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>
#include <QVariantMap>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/library_consistency.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/track.hpp"
#include "engine_change_fixture.hpp"
#include "engine_rates_fixture.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::Track;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void fail(const std::string &caseName, const std::string &what)
{
    std::cerr << "FAIL case " << caseName << ": " << what << "\n";
    ++failures;
}

std::string describe(const std::vector<CuePoint> &cues)
{
    std::string out = "[";
    for (const auto &cue : cues) {
        out += cue.kind == CuePoint::Kind::Hot ? " hot " + std::to_string(cue.hotCueNumber) : " memory";
        out += "@" + std::to_string(static_cast<long long>(cue.positionMs));
    }
    return out + " ]";
}

CuePoint hot(int pad, double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    return cue;
}

CuePoint memory(double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = ms;
    return cue;
}

bool hasPad(const std::vector<CuePoint> &cues, int pad)
{
    return std::any_of(cues.begin(), cues.end(), [pad](const CuePoint &c) {
        return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad;
    });
}

// A pad number the track does not use yet.
int freePad(const std::vector<CuePoint> &cues)
{
    for (int pad = 8; pad >= 1; --pad) {
        if (!hasPad(cues, pad)) {
            return pad;
        }
    }
    return 0;
}

// A position well away from every cue the track has.
double clearPosition(const std::vector<CuePoint> &cues, double durationMs)
{
    double best = 0.0;
    double bestGap = -1.0;
    for (double fraction : {0.6, 0.45, 0.3, 0.75, 0.15}) {
        const double ms = std::floor(durationMs * fraction);
        double gap = 1e12;
        for (const auto &cue : cues) {
            gap = std::min(gap, std::abs(cue.positionMs - ms));
        }
        if (gap > bestGap) {
            bestGap = gap;
            best = ms;
        }
    }
    return best;
}

bool notesSay(const SaveLoopResult &result, const QString &words)
{
    return result.notes.join(QLatin1Char(' ')).contains(words);
}

// The save left exactly one change alone and said why in the words the
// page shows (#424 condition 1), and counted it where the summary counts.
void expectLeftAloneSaying(const std::string &caseName, const SaveLoopResult &result, const QString &words)
{
    if (!notesSay(result, words)) {
        fail(caseName, "no note \"..." + words.toStdString() + "\"");
    }
    if (result.leftAloneIds.size() != 1) {
        fail(caseName, "left alone " + std::to_string(result.leftAloneIds.size()) + " change(s), not 1");
    }
}

void expectLeftAlone(const std::string &caseName, const SaveLoopResult &result, const QString &what)
{
    expectLeftAloneSaying(caseName, result,
                          QStringLiteral(" was left alone: its %1 changed on the stick after you chose this. "
                                         "Look at it again on this page and choose anew.")
                              .arg(what));
}

// The same when the track could not be read again at Save.
void expectLeftAloneUnreadable(const std::string &caseName, const SaveLoopResult &result, const QString &what)
{
    expectLeftAloneSaying(caseName, result,
                          QStringLiteral(" was left alone: its %1 could not be read again at Save, so Seabass "
                                         "cannot tell what changed on the stick.")
                              .arg(what));
}

struct Stick
{
    fs::path root;
    std::string str() const { return pathToUtf8(root); }
    std::string pioneer() const { return pathToUtf8(root / "PIONEER"); }
    QString pioneerQ() const { return pathToQString(root / "PIONEER"); }
    QString engineQ() const { return pathToQString(root / "Engine Library"); }
};

Stick freshStick(const std::string &name)
{
    Stick stick{testing::scratchRoot() / ("seabass_stale_cues_" + name)};
    std::error_code ec;
    fs::remove_all(stick.root, ec);
    fs::create_directories(stick.root.parent_path());
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "cue-offsets" / "stick", stick.root,
             fs::copy_options::recursive);
    return stick;
}

// The cue-offsets fixture track with a rekordbox hot cue and a memory cue.
const char *const File = "beats-C-badcrc-44100.mp3";

std::optional<Track> rekordboxRowOf(const Stick &stick, const char *file)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    auto rows = reader.readTracks();
    reader.fillCues(rows);
    for (auto &row : rows) {
        if (pathFromUtf8(row.filePath).filename() == pathFromUtf8(file)) {
            return row;
        }
    }
    return std::nullopt;
}

std::optional<Track> rekordboxRow(const Stick &stick)
{
    return rekordboxRowOf(stick, File);
}

SaveLoopResult save(const Stick &stick, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    LibraryCatalogCache::instance().invalidate("rekordbox", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("onelibrary", stick.pioneer());
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerQ(), stick.engineQ());
    SaveLoopResult result = runSaveLoop(changes, ctx);
    if (!result.error.isEmpty()) {
        std::cerr << "save: " << result.error.toStdString() << "\n";
    }
    return result;
}

// The player adds one hot cue on a free pad to the track's rekordbox
// analysis file, as a CDJ does with the stick in it. Returns the pad.
int playerAddsRekordboxCue(const Stick &stick, const std::string &caseName)
{
    auto now = rekordboxRow(stick);
    if (!now) {
        fail(caseName, "the fixture row is gone");
        return 0;
    }
    std::vector<CuePoint> cues = now->cues;
    const int pad = freePad(cues);
    if (pad == 0) {
        fail(caseName, "no free pad on the fixture track");
        return 0;
    }
    cues.push_back(hot(pad, clearPosition(cues, now->durationSeconds * 1000.0)));
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(now->analysisFile, cues);
    std::cout << "case " << caseName << ": player wrote " << describe(cues) << "\n";
    return pad;
}

// One of the three rekordbox cases. makeChange builds the change from the
// rows read before the player's edit.
//
// With playerTouches false nobody touches the stick between staging and
// Save: the change writes and nothing is left alone, so a check that leaves
// everything alone does not pass the other cases.
void runRekordboxCase(const std::string &caseName,
                      const std::function<std::shared_ptr<PendingChange>(const Stick &, const Track &)> &makeChange,
                      bool playerTouches = true)
{
    const Stick stick = freshStick(caseName + (playerTouches ? "" : "_untouched"));
    const auto staged = rekordboxRow(stick);
    if (!staged) {
        fail(caseName, "the fixture row is missing");
        return;
    }
    std::cout << "case " << caseName << ": staged from " << describe(staged->cues) << "\n";
    auto change = makeChange(stick, *staged);

    if (!playerTouches) {
        const std::string name = caseName + " untouched";
        const SaveLoopResult result = save(stick, {change});
        const auto after = rekordboxRow(stick);
        std::cout << "case " << name << ": after save " << (after ? describe(after->cues) : "gone") << ", notes \""
                  << result.notes.join(QLatin1Char(' ')).toStdString() << "\"\n";
        if (!result.error.isEmpty()) {
            fail(name, "the save failed: " + result.error.toStdString());
            return;
        }
        if (!result.leftAloneIds.isEmpty() || notesSay(result, QStringLiteral("was left alone"))) {
            fail(name, "a change nobody touched was left alone as changed");
        }
        if (result.appliedIds.size() != 1 || !after || after->cues.size() <= staged->cues.size()) {
            fail(name, "the change did not write its cues");
        }
        return;
    }

    const int pad = playerAddsRekordboxCue(stick, caseName);
    if (pad == 0) {
        return;
    }

    const SaveLoopResult result = save(stick, {change});
    const auto after = rekordboxRow(stick);
    if (!after) {
        fail(caseName, "the row is gone after the save");
        return;
    }
    const bool kept = hasPad(after->cues, pad);
    const bool said = notesSay(result, QString::fromStdString(staged->title.empty() ? File : staged->title))
        || notesSay(result, QString::fromLatin1(File));
    std::cout << "case " << caseName << ": after save " << describe(after->cues) << ", player pad " << pad
              << (kept ? " kept" : " LOST") << ", notes \"" << result.notes.join(QLatin1Char(' ')).toStdString()
              << "\"\n";
    if (!result.error.isEmpty()) {
        // A save that fails writes nothing, so a kept pad proves nothing.
        fail(caseName, "the save failed: " + result.error.toStdString());
        return;
    }
    if (!kept) {
        fail(caseName, "the player's pad " + std::to_string(pad) + " was written over silently"
                           + (said ? " (a note names the track, but the cue is gone)" : ""));
    }
    expectLeftAlone(caseName, result, QStringLiteral("cues"));
}

std::vector<CuePoint> withExtra(const Track &row)
{
    std::vector<CuePoint> cues = row.cues;
    cues.push_back(hot(freePad(cues) == 0 ? 8 : 7, 9000.0));
    return cues;
}

void copiesCase(bool playerTouches = true)
{
    runRekordboxCase("copies", [](const Stick &stick, const Track &row) {
        // The source is a real row of the stick, holding one cue more than
        // the target: the look before Save reads the source again too, and
        // a source the stick does not have could not be read (#424).
        DuplicatesCopyOp op;
        auto twin = rekordboxRowOf(stick, TwinFile);
        if (!twin) {
            fail("copies", "the fixture's second track is missing");
            twin = row;
        }
        infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer())
            .writeCuesToAnalysisFile(twin->analysisFile, withExtra(row));
        op.source = rekordboxRowOf(stick, TwinFile).value_or(*twin);
        op.targets = {row};
        op.targetShiftMs = {0.0};
        return std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), QStringLiteral("group"),
                                                op);
        }, playerTouches);
}

void cleanupCase(bool playerTouches = true)
{
    runRekordboxCase("cleanup", [](const Stick &stick, const Track &row) {
        // The survivor is the fixture track; the doomed twin is another
        // real row of the stick, so the removal can succeed and the save
        // gets as far as writing the survivor's cues.
        const auto twin = rekordboxRowOf(stick, "beats-A-notag-44100.mp3");
        assert(twin && "the fixture has a second track");
        Track doomed = *twin;
        domain::DuplicateCleanupPlan plan;
        plan.survivor = row;
        plan.toRemove = {doomed};
        plan.group.tracks = {plan.survivor, doomed};
        plan.removedShiftMs = {0.0};
        plan.mergedCuesForSurvivor = withExtra(row);
        plan.mergedCuesForSurvivor.push_back(memory(7000.0));
        return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1);
        }, playerTouches);
}

void metadataCase()
{
    runRekordboxCase("metadata", [](const Stick &stick, const Track &row) {
        domain::MetadataRestoreProposal proposal;
        proposal.stickTrack = row;
        proposal.cues = withExtra(row);
        proposal.cuesOffered = true;
        return std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"), stick.pioneerQ(),
                                                       QString::fromStdString(row.sourceId), proposal, 1);
    });
}

std::shared_ptr<PendingChange> restoreOf(const Stick &stick, const domain::MetadataRestoreProposal &proposal,
                                         int id)
{
    return std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"), stick.pioneerQ(),
                                                   QString::fromStdString(proposal.stickTrack.sourceId), proposal, id);
}

// Nothing changed on the stick between staging and Save: the restore
// writes, and no note is made. Without this the other cases would pass for
// a check that leaves everything alone.
void controlCase()
{
    const std::string caseName = "control";
    const Stick stick = freshStick(caseName);
    const auto staged = rekordboxRow(stick);
    assert(staged);
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = *staged;
    proposal.cues = withExtra(*staged);
    proposal.cuesOffered = true;
    const SaveLoopResult result = save(stick, {restoreOf(stick, proposal, 1)});
    const auto after = rekordboxRow(stick);
    if (!result.error.isEmpty() || !after) {
        fail(caseName, "the save failed or the row is gone");
        return;
    }
    if (after->cues.size() != proposal.cues.size()) {
        fail(caseName, "the restore did not write: " + describe(after->cues));
    }
    if (!result.leftAloneIds.isEmpty() || notesSay(result, QStringLiteral("was left alone"))) {
        fail(caseName, "a change was left alone with nothing changed: \""
                           + result.notes.join(QLatin1Char(' ')).toStdString() + "\"");
    }
}

// The track's rating as export.pdb holds it now, 0 for none.
std::optional<int> pdbRating(const Stick &stick, const Track &)
{
    const auto row = rekordboxRow(stick);
    if (!row) {
        return std::nullopt;
    }
    return row->rating.value_or(0);
}

// A rating restore staged from the row as read; the player then rates the
// track itself. The player's rating stays, and the note says "rating".
void ratingCase()
{
    const std::string caseName = "rating";
    const Stick stick = freshStick(caseName);
    const auto staged = rekordboxRow(stick);
    assert(staged);
    const int before = pdbRating(stick, *staged).value_or(-1);
    const int players = before == 3 ? 4 : 3;
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = *staged;
    proposal.rating = 5;
    proposal.ratingOffered = true;
    auto change = restoreOf(stick, proposal, 1);
    {
        infrastructure::rekordbox::PdbRowWriter pdb(
            pathToUtf8(stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
        if (!pdb.setTrackRating(static_cast<uint32_t>(std::stoul(staged->sourceId)), players) || !pdb.commit()) {
            fail(caseName, "the player could not rate the track");
            return;
        }
    }
    const SaveLoopResult result = save(stick, {change});
    const int after = pdbRating(stick, *staged).value_or(-1);
    std::cout << "case rating: was " << before << ", player " << players << ", after save " << after << "\n";
    if (after != players) {
        fail(caseName, "the player's rating " + std::to_string(players) + " became " + std::to_string(after));
    }
    expectLeftAlone(caseName, result, QStringLiteral("rating"));
}

// Two changes on one track, staged from the same read and saved together:
// the first one's write must not make the second look changed (#424
// condition 6). Cues first, then the rating, then the other way round.
void sameSaveCase()
{
    for (const bool cuesFirst : {true, false}) {
        const std::string caseName = cuesFirst ? "samesave cues-first" : "samesave rating-first";
        const Stick stick = freshStick(cuesFirst ? "samesave_a" : "samesave_b");
        const auto staged = rekordboxRow(stick);
        assert(staged);
        domain::MetadataRestoreProposal cues;
        cues.stickTrack = *staged;
        cues.cues = withExtra(*staged);
        cues.cuesOffered = true;
        domain::MetadataRestoreProposal rating;
        rating.stickTrack = *staged;
        rating.rating = pdbRating(stick, *staged).value_or(0) == 5 ? 4 : 5;
        rating.ratingOffered = true;
        auto a = restoreOf(stick, cues, 1);
        auto b = restoreOf(stick, rating, 2);
        const SaveLoopResult result = save(stick, cuesFirst ? std::vector{a, b} : std::vector{b, a});
        const auto after = rekordboxRow(stick);
        if (!result.error.isEmpty() || !after) {
            fail(caseName, "the save failed or the row is gone");
            continue;
        }
        if (!result.leftAloneIds.isEmpty()) {
            fail(caseName, "our own write made the other change look changed: \""
                               + result.notes.join(QLatin1Char(' ')).toStdString() + "\"");
        }
        if (after->cues.size() != cues.cues.size()) {
            fail(caseName, "the cues were not written: " + describe(after->cues));
        }
        if (pdbRating(stick, *staged).value_or(-1) != rating.rating.value_or(-2)) {
            fail(caseName, "the rating was not written");
        }
    }
}

// The folder of the track's analysis files, on disk.
fs::path analysisFolderOf(const Stick &stick, const Track &row)
{
    std::string relative = row.analysisFile;
    while (!relative.empty() && (relative.front() == '/' || relative.front() == '\\')) {
        relative.erase(relative.begin());
    }
    return (stick.root / pathFromUtf8(relative)).parent_path();
}

domain::MetadataRestoreProposal extraCueProposal(const Track &staged)
{
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = staged;
    proposal.cues = withExtra(staged);
    proposal.cuesOffered = true;
    return proposal;
}

// The track's analysis files no longer read as analysis files at Save
// (here they hold other bytes): that counts as changed, not as unchanged,
// and the track is left alone (#424 condition 5).
//
// The same from a track staged with no cues at all: an empty baseline is no
// reason to skip the check.
void unreadableCase()
{
    for (const bool emptyBaseline : {false, true}) {
        const std::string caseName = emptyBaseline ? "unreadable empty-baseline" : "unreadable";
        const Stick stick = freshStick(emptyBaseline ? "unreadable_empty" : "unreadable");
        auto staged = rekordboxRow(stick);
        assert(staged);
        if (emptyBaseline) {
            staged->cues.clear();
        }
        auto change = restoreOf(stick, extraCueProposal(*staged), 1);
        int spoilt = 0;
        for (const auto &entry : fs::directory_iterator(analysisFolderOf(stick, *staged))) {
            std::ofstream(entry.path(), std::ios::binary | std::ios::trunc) << std::string(4096, 'x');
            ++spoilt;
        }
        if (spoilt == 0) {
            fail(caseName, "no analysis file to spoil");
            continue;
        }
        const SaveLoopResult result = save(stick, {change});
        if (!result.error.isEmpty()) {
            fail(caseName, "save error " + result.error.toStdString());
        }
        expectLeftAloneUnreadable(caseName, result, QStringLiteral("cues"));
    }
}

// The track's analysis files cannot even be looked at (each is a symlink
// to itself). The backup taken before anything is written cannot copy
// them, so the save stops there and says so: it must not throw, and it
// writes nothing (the files are still the links they were).
void loopedCase()
{
    const std::string caseName = "looped";
    const Stick stick = freshStick(caseName);
    const auto staged = rekordboxRow(stick);
    assert(staged);
    auto change = restoreOf(stick, extraCueProposal(*staged), 1);
    std::vector<fs::path> looped;
    for (const auto &entry : fs::directory_iterator(analysisFolderOf(stick, *staged))) {
        const fs::path file = entry.path();
        fs::remove(file);
        fs::create_symlink(file.filename(), file);
        looped.push_back(file);
    }
    if (looped.empty()) {
        fail(caseName, "no analysis file to make unreadable");
        return;
    }
    SaveLoopResult result;
    try {
        result = save(stick, {change});
    } catch (const std::exception &e) {
        fail(caseName, std::string("the save threw: ") + e.what());
        return;
    }
    if (result.error.isEmpty() && !notesSay(result, QStringLiteral(" was left alone: its cues"))) {
        fail(caseName, "neither an error nor a note: the change went ahead");
    }
    for (const fs::path &file : looped) {
        if (!fs::is_symlink(file)) {
            fail(caseName, pathToUtf8(file) + " was written");
        }
    }
}

// Clean Up: the survivor is as read, but the twin to be removed got a hot
// cue from the player. The whole group is left alone before anything is
// removed, so the twin and its cue are still there (#424 condition 3).
void twinCase()
{
    const std::string caseName = "twin";
    const Stick stick = freshStick(caseName);
    const auto survivor = rekordboxRow(stick);
    const char *const twinFile = "beats-A-notag-44100.mp3";
    const auto twin = rekordboxRowOf(stick, twinFile);
    assert(survivor && twin);
    domain::DuplicateCleanupPlan plan;
    plan.survivor = *survivor;
    plan.toRemove = {*twin};
    plan.group.tracks = {plan.survivor, *twin};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = withExtra(*survivor);
    auto change = std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1);

    std::vector<CuePoint> cues = twin->cues;
    const int pad = freePad(cues);
    assert(pad != 0);
    cues.push_back(hot(pad, clearPosition(cues, twin->durationSeconds * 1000.0)));
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(twin->analysisFile, cues);

    const SaveLoopResult result = save(stick, {change});
    const auto twinAfter = rekordboxRowOf(stick, twinFile);
    const auto survivorAfter = rekordboxRow(stick);
    if (!result.error.isEmpty()) {
        fail(caseName, "the save failed: " + result.error.toStdString());
        return;
    }
    if (!twinAfter || !hasPad(twinAfter->cues, pad)) {
        fail(caseName, "the twin or the player's cue on it is gone");
    }
    if (!survivorAfter || survivorAfter->cues.size() != survivor->cues.size()) {
        fail(caseName, "the survivor was written although its group was left alone");
    }
    expectLeftAlone(caseName, result, QStringLiteral("cues"));
}

void consistencyCase(bool playerTouches = true)
{
    runRekordboxCase("consistency", [](const Stick &stick, const Track &row) {
        // Another real row of the stick stands in for the broken copy.
        const auto broken = rekordboxRowOf(stick, "beats-A-notag-44100.mp3");
        assert(broken && "the fixture has a second track");
        domain::LibraryConsistencyIssue issue;
        issue.kind = domain::LibraryConsistencyIssue::Kind::Repairable;
        issue.survivor = row;
        issue.survivor->format = "rekordbox";
        issue.brokenGroup = {*broken};
        issue.brokenGroup.front().format = "rekordbox";
        issue.survivorCues = withExtra(row);
        return std::make_shared<RepairIssueChange>(stick.pioneerQ(), issue, 1);
        }, playerTouches);
}

// ---- Sync after Rekordbox Export, through its controller ----

using Section = RekordboxExportSyncListModel::Section;

void waitUntilIdle(RekordboxExportSyncController &controller)
{
    QSignalSpy busy(&controller, &RekordboxExportSyncController::busyChanged);
    for (int i = 0; i < 3000 && controller.busy(); ++i) {
        busy.wait(100);
    }
}

std::optional<Track> engineRowById(const std::string &enginePath, const std::string &id)
{
    infrastructure::engine::LibdjinteropEngineReader reader(enginePath);
    reader.setCorrectMp3CueTiming(false);
    for (auto &row : reader.readAll()) {
        if (row.sourceId == id) {
            return row;
        }
    }
    return std::nullopt;
}

void exportSyncCase(const fs::path &fixture)
{
    const std::string caseName = "exportsync";
    const auto stick = testing::makeEngineChangeStick(fixture, "stale_cues_export_sync");
    RekordboxExportSyncController controller;
    controller.analyze(QStringLiteral("TEST"), stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
    if (!controller.errorMessage().isEmpty()) {
        fail(caseName, "analyse: " + controller.errorMessage().toStdString());
        return;
    }
    // Only cues onto Engine; the rest of the proposal stays unticked.
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                "cuesToEngine", "restoresToRekordbox"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    int cueRow = -1;
    std::string engineId;
    const auto &rows = controller.rows()->rows();
    for (std::size_t i = 0; i < rows.size() && cueRow < 0; ++i) {
        if (rows[i].section != Section::CuesToEngine || !rows[i].edit) {
            continue;
        }
        const auto &plan = std::get<domain::CueEdit>(*rows[i].edit).plan;
        const auto &engine = plan.match.trackA.format == "engine" ? plan.match.trackA : plan.match.trackB;
        if (engine.format != "engine" || engine.sourceId.empty()
            || engine.sourceId.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        const auto current = engineRowById(stick.engineUtf8(), engine.sourceId);
        if (current && freePad(current->cues) != 0 && current->durationSeconds > 10.0) {
            cueRow = static_cast<int>(i);
            engineId = engine.sourceId;
        }
    }
    if (cueRow < 0) {
        fail(caseName, "the fixture proposes no cues onto an Engine row with a free pad");
        return;
    }
    controller.setIncluded(cueRow, true);
    controller.stageSelected();
    if (!controller.errorMessage().isEmpty()) {
        fail(caseName, "stage: " + controller.errorMessage().toStdString());
        return;
    }
    std::cout << "case " << caseName << ": staged cue row " << rows[static_cast<std::size_t>(cueRow)].header.key
              << " onto Engine id " << engineId << "\n";

    // The player adds a hot cue on a free pad to that Engine track.
    auto now = engineRowById(stick.engineUtf8(), engineId);
    if (!now) {
        fail(caseName, "the Engine row is gone");
        return;
    }
    std::vector<CuePoint> cues = now->cues;
    const int pad = freePad(cues);
    cues.push_back(hot(pad, clearPosition(cues, now->durationSeconds * 1000.0)));
    infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).writeEngineStoredCues(engineId, cues);
    std::cout << "case " << caseName << ": player wrote " << describe(cues) << "\n";

    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    if (!session) {
        fail(caseName, "no edit session for the stick");
        return;
    }
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    for (int i = 0; i < 1200 && finished.isEmpty(); ++i) {
        finished.wait(100);
    }
    if (finished.isEmpty()) {
        fail(caseName, "the save did not finish");
        return;
    }
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    waitUntilIdle(controller);

    const auto after = engineRowById(stick.engineUtf8(), engineId);
    if (!after) {
        fail(caseName, "the Engine row is gone after the save");
        return;
    }
    const bool kept = hasPad(after->cues, pad);
    const QString notes = summary.value(QStringLiteral("notes")).toString();
    std::cout << "case " << caseName << ": after save " << describe(after->cues) << ", player pad " << pad
              << (kept ? " kept" : " LOST") << ", notes \"" << notes.toStdString() << "\"\n";
    if (!kept) {
        fail(caseName, "the player's pad " + std::to_string(pad) + " was written over silently");
    }
    // Kept because the save failed proves nothing: the save went through,
    // left this one change alone and said so.
    const QString error = summary.value(QStringLiteral("error")).toString();
    if (!error.isEmpty()) {
        fail(caseName, "the save failed: " + error.toStdString());
    }
    if (summary.value(QStringLiteral("leftAlone")).toInt() != 1) {
        fail(caseName, "left alone " + std::to_string(summary.value(QStringLiteral("leftAlone")).toInt())
                           + " unit(s), not 1");
    }
    if (!notes.contains(QStringLiteral(" was left alone: its cues changed on the stick after you chose this."))) {
        fail(caseName, "no note says the track was left alone because its cues changed");
    }
}

// Nobody touches the stick between staging and saving: every cue change the
// fixture proposes, onto Engine and back to rekordbox, is written and none is
// left alone. A false "changed" would come from the save reading a row other
// than the page did: Engine's timeline shift (an MP3's decoder lead-in), its
// main cue, its sample rate, junk cues in the first second, order, colours or
// names. The fixture holds such rows; each one left alone is named.
void exportAllCase(const fs::path &fixture)
{
    const std::string caseName = "exportall";
    const auto stick = testing::makeEngineChangeStick(fixture, "stale_cues_export_all");
    // Each Engine row tells its sample rate: a row that does not, with its
    // audio not on the stick, is refused at Save for that reason (#433),
    // which is not the "changed" this case looks for.
    testing::giveRowsASampleRate(stick.engine, true);
    RekordboxExportSyncController controller;
    controller.analyze(QStringLiteral("TEST"), stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
    if (!controller.errorMessage().isEmpty()) {
        fail(caseName, "analyse: " + controller.errorMessage().toStdString());
        return;
    }
    for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine"}) {
        controller.setSectionIncluded(QString::fromLatin1(section), false);
    }
    int staged = 0;
    int shifted = 0;
    const auto &rows = controller.rows()->rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if ((rows[i].section != Section::CuesToEngine && rows[i].section != Section::RestoresToRekordbox)
            || !rows[i].edit) {
            continue;
        }
        controller.setIncluded(static_cast<int>(i), true);
        ++staged;
        if (const auto *edit = std::get_if<domain::CueEdit>(&*rows[i].edit)) {
            const auto &engine = edit->plan.match.trackA.format == "engine" ? edit->plan.match.trackA
                                                                             : edit->plan.match.trackB;
            if (engine.format == "engine" && engine.cueTimelineShiftMs != 0.0) {
                ++shifted;
            }
        }
    }
    // None of the fixture's Engine rows is shifted today: the count is
    // said, not asked for.
    if (staged < 2) {
        fail(caseName, "the fixture proposes " + std::to_string(staged) + " cue change(s), "
                           + std::to_string(shifted) + " onto a shifted Engine row");
        return;
    }
    controller.stageSelected();
    if (!controller.errorMessage().isEmpty()) {
        fail(caseName, "stage: " + controller.errorMessage().toStdString());
        return;
    }
    std::cout << "case " << caseName << ": staged " << staged << " cue change(s), " << shifted
              << " onto a shifted Engine row\n";

    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    if (!session) {
        fail(caseName, "no edit session for the stick");
        return;
    }
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    for (int i = 0; i < 1200 && finished.isEmpty(); ++i) {
        finished.wait(100);
    }
    if (finished.isEmpty()) {
        fail(caseName, "the save did not finish");
        return;
    }
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    waitUntilIdle(controller);
    const QString notes = summary.value(QStringLiteral("notes")).toString();
    std::cout << "case " << caseName << ": notes \"" << notes.toStdString() << "\"\n";
    if (notes.contains(QStringLiteral("was left alone"))) {
        fail(caseName, "a track nobody touched was left alone as changed");
    }
    // And not quiet for another reason: the save went through and wrote
    // every unit it had.
    const QString error = summary.value(QStringLiteral("error")).toString();
    const int written = summary.value(QStringLiteral("written")).toInt();
    const int total = summary.value(QStringLiteral("total")).toInt();
    std::cout << "case " << caseName << ": wrote " << written << " of " << total << " unit(s), left alone "
              << summary.value(QStringLiteral("leftAlone")).toInt() << "\n";
    if (!error.isEmpty()) {
        fail(caseName, "the save failed: " + error.toStdString());
    }
    if (written == 0 || written != total || summary.value(QStringLiteral("leftAlone")).toInt() != 0) {
        fail(caseName, "wrote " + std::to_string(written) + " of " + std::to_string(total) + " unit(s)");
    }
}

} // namespace

// Not a pass/fail case, and not registered with ctest: how long the look at
// the stick before writing (#424, every change's beforeSave()) takes for a
// restore of many tracks and for rating edits of many tracks, next to the
// save it comes before. On the fixture's copy in the test scratch folder,
// so the medium is that disk, not a stick.
void timingCase(const fs::path &fixture)
{
    using Clock = std::chrono::steady_clock;
    const auto seconds = [](Clock::time_point from) {
        return std::chrono::duration<double>(Clock::now() - from).count();
    };
    for (const std::string kind : {"restore", "rating"}) {
        for (const std::size_t wanted : {std::size_t{500}, std::size_t{0}}) {
            const auto stick = testing::makeEngineChangeStick(
                fixture, "stale_cues_timing_" + kind + "_" + std::to_string(wanted));
            infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer));
            auto rows = reader.readTracks();
            reader.fillCues(rows);
            std::vector<std::shared_ptr<PendingChange>> changes;
            int id = 1;
            for (const auto &row : rows) {
                if (wanted != 0 && changes.size() >= wanted) {
                    break;
                }
                if (row.analysisFile.empty()) {
                    continue;
                }
                if (kind == "restore") {
                    changes.push_back(std::make_shared<RestoreMetadataChange>(
                        QStringLiteral("rekordbox"), stick.pioneerPath(), QString::fromStdString(row.sourceId),
                        extraCueProposal(row), id++));
                } else {
                    changes.push_back(std::make_shared<TrackFieldEditChange>(
                        stick.pioneerPath(), stick.enginePath(), row.filePath, "T",
                        TrackFieldValue{TrackField::Rating, row.rating.value_or(0) == 5 ? 4 : 5, {}},
                        findTrackRows(stick.pioneerPath(), stick.enginePath(), row.filePath)));
                }
            }
            LibraryCatalogCache::instance().invalidate("rekordbox", pathToUtf8(stick.pioneer));
            LibraryCatalogCache::instance().invalidate("onelibrary", pathToUtf8(stick.pioneer));
            double look = 0.0;
            {
                application::CancellationToken token;
                SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerPath(),
                                stick.enginePath());
                const auto from = Clock::now();
                for (const auto &change : changes) {
                    change->beforeSave(ctx);
                }
                closeStagedTrackReaders(ctx);
                look = seconds(from);
            }
            LibraryCatalogCache::instance().invalidate("rekordbox", pathToUtf8(stick.pioneer));
            LibraryCatalogCache::instance().invalidate("onelibrary", pathToUtf8(stick.pioneer));
            application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerPath(),
                            stick.enginePath());
            const auto from = Clock::now();
            const SaveLoopResult result = runSaveLoop(changes, ctx);
            const double whole = seconds(from);
            std::cout << "timing " << kind << " tracks=" << changes.size() << " look=" << look << "s ("
                      << (changes.empty() ? 0.0 : 1000.0 * look / static_cast<double>(changes.size()))
                      << " ms/track) save=" << whole << "s written=" << result.appliedIds.size()
                      << " leftAlone=" << result.leftAloneIds.size()
                      << (result.error.isEmpty() ? "" : " error=" + result.error.toStdString()) << "\n";
        }
    }
}

int main(int argc, char **argv)
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = testing::scratchRoot() / "stale_cues_after_return_home";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: stale_cues_after_return_test copies|cleanup|metadata|control|rating|samesave|unreadable|looped|twin|consistency|untouched|exportsync|exportall|timing [fixture]\n";
        return 2;
    }
    const std::string which = argv[1];
    if (which == "copies") {
        copiesCase();
    } else if (which == "cleanup") {
        cleanupCase();
    } else if (which == "metadata") {
        metadataCase();
    } else if (which == "control") {
        controlCase();
    } else if (which == "rating") {
        ratingCase();
    } else if (which == "samesave") {
        sameSaveCase();
    } else if (which == "unreadable") {
        unreadableCase();
    } else if (which == "looped") {
        loopedCase();
    } else if (which == "twin") {
        twinCase();
    } else if (which == "consistency") {
        consistencyCase();
    } else if (which == "untouched") {
        copiesCase(false);
        cleanupCase(false);
        consistencyCase(false);
    } else if (which == "exportsync" && argc >= 3) {
        exportSyncCase(pathFromUtf8(argv[2]));
    } else if (which == "exportall" && argc >= 3) {
        exportAllCase(pathFromUtf8(argv[2]));
    } else if (which == "timing" && argc >= 3) {
        timingCase(pathFromUtf8(argv[2]));
    } else {
        std::cerr << "unknown case or missing fixture argument\n";
        return 2;
    }
    return failures ? 1 : 0;
}
