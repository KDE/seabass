// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/rekordbox_baseline_ledger.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/summarize_engine_update.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track_matching.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "seabass_version.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

std::string baselineStickRelativePath(const std::string &stickRoot, const std::string &filePath)
{
    return application::stickRelativePathOf(filePath, stickRoot);
}

std::string baselinePathKey(const std::string &stickRelativePath)
{
    return stickRelativePath.empty() ? std::string() : application::normalizedPathKey(stickRelativePath);
}

std::vector<domain::SeabassWrite> seabassWritesFor(const std::string &stickRoot,
                                                   const std::vector<RekordboxWrite> &writes)
{
    std::vector<domain::SeabassWrite> out;
    for (const auto &write : writes) {
        const std::string key = baselinePathKey(baselineStickRelativePath(stickRoot, write.filePath));
        if (!key.empty()) {
            out.push_back({key, write.cues, write.rating});
        }
    }
    return out;
}

BaselineAtSaveStart readBaselineAtSaveStart(const SaveContext &ctx)
{
    BaselineAtSaveStart start;
    const std::string stickRoot = ctx.stickRoot();
    start.inStep = !stickRoot.empty() && infrastructure::local::rekordboxBaselineInStep(pathFromUtf8(stickRoot));
    if (start.inStep) {
        infrastructure::local::savedSinceRecordInStep(pathFromUtf8(stickRoot), &start.inStepBefore);
    }
    if (ctx.rekordboxPath().isEmpty()) {
        return start;  // a save that cannot write the rekordbox side keeps out of it
    }
    const fs::path file = infrastructure::paths::stickRekordboxBaseline(pathFromUtf8(stickRoot));
    std::error_code ec;
    const bool there = fs::exists(file, ec);
    if (ec) {
        start.notLookedAt = ec.message();
    } else if (!there) {
        return start;
    } else {
        start.exists = true;
        start.file = pathToUtf8(file);
        start.baselineSequence =
            infrastructure::local::readRekordboxBaselineSequence(pathFromUtf8(stickRoot), &start.error);
    }
    const auto pdb = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
    if (pdb.hasRekordboxLibrary) {
        start.pdbSequence = pdb.librarySequence;
    }
    return start;
}

namespace
{

// export.pdb's side of the stick as it is now, and what the page reads
// beside it.
struct RekordboxSide
{
    std::vector<domain::Track> tracks;  // no cues
    application::EngineUpdateStickFacts facts;
};

RekordboxSide readRekordboxSide(const SaveContext &ctx)
{
    RekordboxSide side;
    const std::string rekordbox = ctx.rekordboxPath().toStdString();
    side.facts = infrastructure::local::readEngineUpdateStickFacts(rekordbox, ctx.enginePath().toStdString());
    side.tracks = infrastructure::rekordbox::KaitaiRekordboxReader(rekordbox).readTracks();
    return side;
}

domain::RekordboxBaseline asRecord(const RekordboxSide &side)
{
    return domain::baselineFrom(
        side.tracks, side.facts.rekordboxPlaylists, side.facts.currentSequence,
        [&](const std::string &path) { return baselineStickRelativePath(side.facts.stickRoot, path); },
        [](const std::string &relative) { return baselinePathKey(relative); });
}

// Engine's rows, their cues as Engine has them: no lead-in read from any
// MP3, which only a comparison within half a beat follows here.
std::vector<domain::Track> readEngineRows(const SaveContext &ctx)
{
    infrastructure::engine::LibdjinteropEngineReader reader(ctx.enginePath().toStdString());
    reader.setCorrectMp3CueTiming(false);
    std::vector<domain::Track> rows = reader.readTracks();
    // In no playlist for that reason: a song rekordbox alone took out would
    // go down in the record as taken out in both (#643).
    if (!reader.playlistsUnread().empty()) {
        throw std::runtime_error("Engine's playlists could not be read (" + reader.playlistsUnread() + ")");
    }
    std::erase_if(rows, [](const domain::Track &row) { return !row.streamingSource.empty(); });
    return rows;
}

using PairedRows = std::map<const domain::Track *, const domain::Track *>;  // rekordbox's by Engine's

// `before`: Engine's playlists before the save; nullptr for a save that left
// export.pdb alone, where nothing of rekordbox's is the save's own.
domain::EngineAfterSave engineAfterSave(const RekordboxSide &side, const std::vector<domain::Track> &engine,
                                        const PairedRows &paired, const std::map<std::string, std::int64_t> *before)
{
    domain::EngineAfterSave out;
    for (const auto &node : side.facts.enginePlaylists) {
        bool putHere = false;
        if (before != nullptr) {
            const auto was = before->find(node.path);
            putHere = was == before->end() || was->second != node.id;
        }
        const auto [it, first] = out.playlists.try_emplace(
            node.path, domain::EngineAfterSave::Node{node.folder, node.countAtPath, {}, node.titles, putHere});
        if (!first) {
            it->second.count = std::max(it->second.count + 1, node.countAtPath);
        }
    }
    std::map<std::string, std::vector<domain::MemberEntry>> entries;
    std::size_t seen = 0;
    for (const auto &row : engine) {
        // Under rekordbox's key where the two pair, as the planner has it.
        const auto pair = paired.find(&row);
        const std::string &file = pair == paired.end() ? row.filePath : pair->second->filePath;
        const std::string key = baselinePathKey(baselineStickRelativePath(side.facts.stickRoot, file));
        if (key.empty()) {
            continue;
        }
        const auto [it, first] = out.tracks.try_emplace(key, domain::EngineAfterSave::Track{row.rating, row.comment, 1});
        if (!first) {
            ++it->second.rows;
        }
        for (const auto &membership : row.playlists) {
            entries[membership.name].push_back({membership.position, seen++, key});
        }
    }
    // Two tracks of rekordbox's under one key, as the planner has it (#490):
    // not clear, as a file with two rows is not.
    for (const auto &key : domain::twinTrackKeys(side.tracks, [&](const domain::Track &track) {
             return baselinePathKey(baselineStickRelativePath(side.facts.stickRoot, track.filePath));
         })) {
        if (const auto it = out.tracks.find(key); it != out.tracks.end()) {
            ++it->second.rows;
        }
    }
    for (auto &[path, list] : entries) {
        if (const auto it = out.playlists.find(path); it != out.playlists.end()) {
            it->second.members = domain::orderedMembers(std::move(list));
        }
    }
    return out;
}

// The cues of the rows the record does not have yet: only theirs are read.
// They go in where both libraries have the same; where they differ, the
// row goes in without, and the next sync compares them as it finds them.
void fillCuesOfNewTracks(SaveContext &ctx, domain::RekordboxBaseline &now, const domain::RekordboxBaseline &record,
                         const RekordboxSide &side, const PairedRows &paired)
{
    // Not one that Engine lacks, or whose rating or comment is still to be
    // settled: it does not go in, and every save would read it again.
    std::set<const domain::Track *> inEngine;
    for (const auto &[engineRow, rekordboxRow] : paired) {
        if (domain::ratingAndCommentSettled(rekordboxRow->rating, rekordboxRow->comment, engineRow->rating,
                                            engineRow->comment)) {
            inEngine.insert(rekordboxRow);
        }
    }
    std::vector<domain::Track> fresh;
    for (const auto &track : side.tracks) {
        const std::string key = baselinePathKey(baselineStickRelativePath(side.facts.stickRoot, track.filePath));
        if (!key.empty() && !record.findTrack(key) && inEngine.contains(&track)) {
            fresh.push_back(track);
        }
    }
    if (fresh.empty()) {
        return;
    }
    infrastructure::rekordbox::KaitaiRekordboxReader(ctx.rekordboxPath().toStdString()).fillCues(fresh);
    // Engine's at the rate this save wrote them at (#433).
    std::set<std::string> freshIds;
    for (const auto &track : fresh) {
        freshIds.insert(track.sourceId);
    }
    std::vector<domain::Track> theirRows;
    std::map<std::string, std::size_t> theirRowOf;  // by rekordbox's sourceId
    for (const auto &[engineRow, rekordboxRow] : paired) {
        if (freshIds.contains(rekordboxRow->sourceId)
            && theirRowOf.emplace(rekordboxRow->sourceId, theirRows.size()).second) {
            theirRows.push_back(*engineRow);
        }
    }
    infrastructure::engine::LibdjinteropEngineReader engineReader(ctx.enginePath().toStdString());
    engineReader.setCorrectMp3CueTiming(false);
    useSaveRates(ctx, engineReader, ctx.enginePath().toStdString());
    engineReader.fillCues(theirRows);
    const domain::RekordboxBaseline read = domain::baselineFrom(
        fresh, {}, 0, [&](const std::string &path) { return baselineStickRelativePath(side.facts.stickRoot, path); },
        [](const std::string &relative) { return baselinePathKey(relative); });
    for (const auto &track : fresh) {
        const std::string key = baselinePathKey(baselineStickRelativePath(side.facts.stickRoot, track.filePath));
        const auto found = theirRowOf.find(track.sourceId);
        const domain::BaselineTrack *row = read.findTrack(key);
        if (found == theirRowOf.end() || !row) {
            continue;
        }
        const domain::Track &theirs = theirRows[found->second];
        if (!domain::sameCuesForSync(track.cues, theirs.cues, domain::cueToleranceMsFor(track.bpm, theirs.bpm))) {
            continue;
        }
        for (const std::size_t i : now.trackRowsOf(key)) {
            now.tracks[i].cues = row->cues;
        }
    }
}

// The number and the rows' own facts as rekordbox has them now, once
// nothing of its library is left to sync (#451). What the record has
// otherwise than rekordbox stays so: a refusal says why it cannot be
// synced yet, and is offered once that is out of the way. The badge, which
// looks at the sequence alone, is quiet about it until rekordbox's next
// export: two Engine playlists at a path or another title there, two rows
// of a file, a file not on the stick, a folder where a playlist should be,
// a delete held up by what is inside.
void moveToThisExport(domain::RekordboxBaseline &record, const domain::RekordboxBaseline &now)
{
    record.pdbSequence = now.pdbSequence;
    for (auto &row : record.tracks) {
        if (const domain::BaselineTrack *track = now.findTrack(row.pathKey);
            track && now.trackRowsOf(row.pathKey).size() == 1) {
            row.stickRelativePath = track->stickRelativePath;
            row.analysisFile = track->analysisFile;
            row.pdbId = track->pdbId;
            row.bpm = track->bpm;
            row.durationMs = track->durationMs;
        }
    }
}

}  // namespace

void readRekordboxBeforeSave(const SaveContext &ctx, BaselineAtSaveStart &start)
{
    if (!start.exists || ctx.enginePath().isEmpty()) {
        return;
    }
    try {
        const RekordboxSide side = readRekordboxSide(ctx);
        for (const auto &node : side.facts.enginePlaylists) {
            start.enginePlaylists.emplace(node.path, node.id);
        }
        start.side = asRecord(side);
    } catch (const std::exception &e) {
        start.sideError = e.what();
    }
}

std::string baselineWriter()
{
    return std::string("Seabass ") + version::Number;
}

namespace
{

// recordOriginLedger's work. `inStep`: whether the record has every change
// Seabass made once this returns; as at save start when it comes in.
QString recordSave(SaveContext &ctx, const BaselineAtSaveStart &start, const SaveContext::AfterCommit &after,
                   const std::string &label, bool &inStep)
{
    if (!start.exists && start.notLookedAt.empty()) {
        return {};
    }
    const bool hasWrites = !after.rekordboxWrites.empty();
    if (ctx.saveFailed()) {
        return {};  // went back: export.pdb is where it was, and so is the record
    }
    const QString failed = hasWrites
        ? QStringLiteral("This save's cue and rating writes onto rekordbox could not be recorded in the stick's "
                         "rekordbox baseline (%1). Sync after Rekordbox Export will not know Seabass wrote them, and "
                         "asks rather than restores.")
        : QStringLiteral("The record of this stick's last rekordbox export could not be moved on with this save (%1). "
                         "The next Sync after Rekordbox Export compares with the older record.");

    const bool wasInStep = std::exchange(inStep, false);  // until the end says otherwise
    // A record that could not be looked at is said when the save had
    // something for it, and nothing is written over it.
    if (!start.notLookedAt.empty()) {
        const auto now = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
        const bool moved = now.librarySequence != start.pdbSequence.value_or(now.librarySequence);
        if (hasWrites || moved) {
            return failed.arg(QStringLiteral("the record could not be read: %1")
                                  .arg(QString::fromStdString(start.notLookedAt)));
        }
        return {};
    }

    // Current at save start: the record follows export.pdb's sequence to
    // where this save left it, whether or not the save wrote a cue or a
    // rating (a playlist or a folder moves it too, #404). Not current means
    // rekordbox exported in between, and following would hide that export's
    // changes.
    const bool current = start.baselineSequence && start.pdbSequence && *start.baselineSequence == *start.pdbSequence;
    std::optional<std::uint64_t> nowSequence;
    if (current) {
        const auto now = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
        if (!now.hasRekordboxLibrary) {
            return failed.arg(QStringLiteral("export.pdb could not be read after the save"));
        }
        nowSequence = now.librarySequence;
    }
    const std::string stickRoot = ctx.stickRoot();
    std::string error;
    auto baseline = infrastructure::local::readRekordboxBaseline(pathFromUtf8(stickRoot), &error);
    if (!error.empty()) {
        return failed.arg(QString::fromStdString(error));
    }
    if (!baseline) {
        return {};  // gone since the save started; nothing to merge into
    }
    baseline->authorUnknown = !start.inStep;  // whatever becomes of the look below
    // The save's own playlists, members and tracks first, so a track that
    // came with this save is listed when its writes are merged.
    std::string sequenceNote = "sequence left at " + std::to_string(baseline->pdbSequence) + " (not current at save start)";
    std::string itemsNote;
    const auto pdbNow = nowSequence
        ? nowSequence
        : [&]() -> std::optional<std::uint64_t> {
              const auto now = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
              return now.hasRekordboxLibrary ? std::optional<std::uint64_t>(now.librarySequence) : std::nullopt;
          }();
    const bool moved = pdbNow && start.pdbSequence && *pdbNow != *start.pdbSequence;
    bool tookOver = false;
    // Also on a save that left export.pdb alone: an edit made in rekordbox
    // alone and then in Engine alone is in both only now.
    if (pdbNow && start.pdbSequence && !ctx.enginePath().isEmpty()) {
        try {
            if (moved && !start.side) {
                throw std::runtime_error("export.pdb was not read before the save"
                                         + (start.sideError.empty() ? std::string() : ": " + start.sideError));
            }
            RekordboxSide side = readRekordboxSide(ctx);
            std::vector<domain::Track> engine = readEngineRows(ctx);
            PairedRows paired;
            for (const auto &[ours, theirs] : application::engineUpdatePairs(side.tracks, engine)) {
                paired.emplace(theirs, ours);
            }
            if (side.facts.baseline) {
                *baseline = *side.facts.baseline;
            }
            baseline->authorUnknown = !start.inStep;  // the log has this save's own backups by now
            domain::RekordboxBaseline now = asRecord(side);
            fillCuesOfNewTracks(ctx, now, *baseline, side, paired);
            const auto adopted =
                domain::adoptAgreed(*baseline, moved ? *start.side : now, now,
                                    engineAfterSave(side, engine, paired, moved ? &start.enginePlaylists : nullptr));
            // An origin alone is worth writing (#559): an entry the save
            // put back is Seabass's though the lists were equal already.
            tookOver = adopted.taken > 0 || adopted.originsChanged;
            itemsNote = "; took over " + std::to_string(adopted.taken)
                + " playlist and track change(s) both libraries have, " + std::to_string(adopted.left.size())
                + " left for the next sync";
            if (!current || !start.inStep) {
                application::EngineUpdateStickFacts facts = side.facts;
                facts.baseline = *baseline;
                const auto plan = domain::EngineUpdatePlanner::plan(
                    application::buildEngineUpdateInput(side.tracks, std::move(engine), std::move(facts)));
                if (!application::engineUpdateTouchesLibrary(plan)) {
                    tookOver = true;
                    moveToThisExport(*baseline, now);
                    // A refusal is still open, and the record keeps its item.
                    baseline->authorUnknown = baseline->authorUnknown && application::engineUpdateLeavesOpen(plan);
                    sequenceNote = "Engine has all of the export, sequence now " + std::to_string(baseline->pdbSequence);
                }
            }
        } catch (const std::exception &e) {
            // The save counts; the record stays whole as it was.
            ctx.log().record(std::string("rekordbox baseline: left as it was, at sequence ")
                             + std::to_string(baseline->pdbSequence) + ": " + e.what());
            inStep = wasInStep && !moved && !hasWrites;
            return {};
        }
    }
    if (!hasWrites && !tookOver && (!nowSequence || *nowSequence == *start.pdbSequence)) {
        inStep = wasInStep;
        return {};  // nothing both libraries have that the record lacks
    }
    const auto writes = seabassWritesFor(stickRoot, after.rekordboxWrites);
    const auto unlisted = domain::recordSeabassWrites(*baseline, writes);

    if (nowSequence) {
        baseline->pdbSequence = *nowSequence;
        sequenceNote = "sequence now " + std::to_string(*nowSequence);
    }
    baseline->recordedAtUnix =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    baseline->writer = baselineWriter();
    if (!infrastructure::local::writeRekordboxBaseline(
            pathFromUtf8(stickRoot), *baseline, [&](const std::string &path) { ctx.backupOnce(path, label); },
            &error)) {
        return failed.arg(QString::fromStdString(error));
    }
    ctx.log().record("rekordbox baseline: recorded " + std::to_string(writes.size() - unlisted.size())
                     + " of Seabass's own write(s), " + std::to_string(unlisted.size()) + " for tracks it does not list; "
                     + sequenceNote + itemsNote);
    inStep = !baseline->authorUnknown;
    return {};
}

}  // namespace

QString recordOriginLedger(SaveContext &ctx, const BaselineAtSaveStart &start, const SaveContext::AfterCommit &after,
                           const std::string &label)
{
    bool inStep = start.inStep;
    QString warning;
    try {
        warning = recordSave(ctx, start, after, label, inStep);
    } catch (const std::exception &e) {
        // Its backup, or the note of that (#589): the save has landed and
        // must not be called failed. The record stays as it is, not in step.
        inStep = false;
        ctx.log().record(std::string("rekordbox baseline: not recorded: ") + e.what());
        warning = QStringLiteral("The record of this stick's last rekordbox export could not be moved on with this save (%1). "
                                 "The next Sync after Rekordbox Export compares with the older record.")
                      .arg(QString::fromStdString(e.what()));
    }
    ctx.noteRecordInStep(inStep);
    return warning;
}

void noteRecordAfterUndo(SaveContext &ctx, bool before)
{
    const std::string stickRoot = ctx.stickRoot();
    if (stickRoot.empty() || ctx.rekordboxPath().isEmpty()) {
        return;
    }
    std::string error;
    const auto record = infrastructure::local::readRekordboxBaseline(pathFromUtf8(stickRoot), &error);
    const auto pdb = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
    ctx.noteRecordInStep(record && !record->authorUnknown
                         && (before || (pdb.hasRekordboxLibrary && pdb.librarySequence == record->pdbSequence)));
}

void logRecordInStep(SaveContext &ctx, const BaselineAtSaveStart &start, bool wentBack)
{
    const std::string stickRoot = ctx.stickRoot();
    if (stickRoot.empty()) {
        return;
    }
    const bool inStep = ctx.saveFailed() ? wentBack && start.inStep : ctx.recordInStep();
    if (!inStep || !infrastructure::local::savedSinceRecordInStep(pathFromUtf8(stickRoot))) {
        return;  // the last also for a save that took no backup, which nothing needs to be said of
    }
    std::string line = infrastructure::local::RecordInStepLogLine;
    if (ctx.saveFailed() ? start.inStepBefore : start.inStep) {
        line += infrastructure::local::RecordInStepBefore;
    }
    ctx.log().record(line);
}

}  // namespace seabass::gui
