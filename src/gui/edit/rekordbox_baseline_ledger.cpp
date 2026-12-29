// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/product_names.hpp"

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
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/paths/absence_check.hpp"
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
                                                   const std::vector<RekordboxWrite> &writes,
                                                   const BaselineKeyFunction &pathKeyOf)
{
    std::vector<domain::SeabassWrite> out;
    for (const auto &write : writes) {
        const std::string key = pathKeyOf(baselineStickRelativePath(stickRoot, write.filePath));
        if (!key.empty()) {
            out.push_back({key, write.cues, write.rating, write.comment, write.genre, write.cuesBefore,
                           write.cuesMoved, write.engineMoved});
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
    // The record's companion (#368) goes wherever the record goes: into the
    // save's backups when it is there, so Undo puts the two back together.
    {
        const fs::path more = infrastructure::paths::stickRekordboxBaselineMore(pathFromUtf8(stickRoot));
        std::error_code moreEc;
        if (infrastructure::existsAsWindowsSaysIt(more, moreEc) && !moreEc) {
            start.moreFile = pathToUtf8(more);
        } else if (moreEc) {
            // Not known to be absent: the record is not written without it
            // in the backup, as for a record that could not be looked at.
            start.notLookedAt = pathToUtf8(more) + ": " + moreEc.message();
        }
    }
    const fs::path file = infrastructure::paths::stickRekordboxBaseline(pathFromUtf8(stickRoot));
    std::error_code ec;
    const bool there = infrastructure::existsAsWindowsSaysIt(file, ec);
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

// export.pdb's side of the stick as it is now, folded as the page folds it
// (#361), and what the page reads beside it.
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
    application::foldEngineUpdateTracksChildren(side.tracks, side.facts);
    return side;
}

// The key of a rekordbox or Engine row, as the side's record has it.
std::string keyOfFile(const RekordboxSide &side, const std::string &filePath)
{
    return side.facts.trackKeys->keyOf(baselineStickRelativePath(side.facts.stickRoot, filePath));
}

// After settleEngineUpdateTrackKeys, as everything below that takes a side.
domain::RekordboxBaseline asRecord(const RekordboxSide &side)
{
    return domain::baselineFrom(
        side.tracks, side.facts.rekordboxPlaylists, side.facts.currentSequence,
        [&](const std::string &path) { return baselineStickRelativePath(side.facts.stickRoot, path); },
        application::trackKeyFunction(side.facts.trackKeys));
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
    // Keys under which rekordbox lists two tracks of almost one name: the
    // planner gives Engine's one row there to no playlist entry and no
    // value it cannot pair for certain (#488 round 4, S2 and M1), and the
    // record follows it only through the next sync, never by agreement.
    std::set<std::string> twoRekordboxRows;
    {
        std::map<std::string, int> rowsOfKey;
        for (const auto &track : side.tracks) {
            if (track.streamingSource.empty()) {
                const std::string key = keyOfFile(side, track.filePath);
                if (side.facts.twoTracksKeys.contains(key) && ++rowsOfKey[key] > 1) {
                    twoRekordboxRows.insert(key);
                }
            }
        }
    }
    std::map<std::string, std::vector<domain::MemberEntry>> entries;
    std::size_t seen = 0;
    for (const auto &row : engine) {
        // Under rekordbox's key where the two pair, as the planner has it.
        const auto pair = paired.find(&row);
        const std::string &file = pair == paired.end() ? row.filePath : pair->second->filePath;
        const std::string key = keyOfFile(side, file);
        if (key.empty()) {
            continue;
        }
        // More than one, too, where the stick cannot tell whose the row is.
        // And where its one row is none of rekordbox's tracks for certain
        // (#488, settleEngineUpdateTwinRows), or rekordbox has two there.
        const int rows = side.facts.trackKeys->unsure().contains(key) || side.facts.notToldKeys.contains(key)
                || twoRekordboxRows.contains(key)
            ? 2
            : 1;
        const auto [it, first] = out.tracks.try_emplace(key, domain::EngineAfterSave::Track{row.rating, row.comment, rows});
        if (!first) {
            ++it->second.rows;
        }
        for (const auto &membership : row.playlists) {
            entries[membership.name].push_back({membership.position, seen++, key});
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
// A row whose cues could not be read stays out (#263).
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
        const std::string key = keyOfFile(side, track.filePath);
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
        application::trackKeyFunction(side.facts.trackKeys));
    std::set<std::string> unread;
    for (const auto &track : fresh) {
        const std::string key = keyOfFile(side, track.filePath);
        if (track.cuesDamaged) {
            unread.insert(key);
            continue;
        }
        const auto found = theirRowOf.find(track.sourceId);
        const domain::BaselineTrack *row = read.findTrack(key);
        if (found == theirRowOf.end() || !row) {
            continue;
        }
        const domain::Track &theirs = theirRows[found->second];
        if (theirs.cuesDamaged
            || !domain::sameCuesForSyncWithEngine(track, theirs)) {
            continue;
        }
        for (const std::size_t i : now.trackRowsOf(key)) {
            now.tracks[i].cues = row->cues;
        }
    }
    if (!unread.empty()) {
        std::erase_if(now.tracks, [&](const domain::BaselineTrack &t) { return unread.contains(t.pathKey); });
        now.trackIndex.invalidate();
    }
}

// The ratings and comments whose remembered answer still holds.
std::set<std::string> answersThatHold(const RekordboxSide &side, const domain::RekordboxBaseline &record)
{
    std::map<std::string, std::string> valid;
    carryRememberedAnswers(side.facts.stickRoot, side.tracks, &record, {}, valid,
                           application::trackKeyFunction(side.facts.trackKeys));
    std::set<std::string> keys;
    for (const auto &[key, state] : valid) {
        keys.insert(key);
    }
    return keys;
}

// The number and the rows' own facts as rekordbox has them now, once
// nothing of its library is left to sync (#451). What the record has
// otherwise than rekordbox stays so: a refusal says why it cannot be
// synced yet, and is offered once that is out of the way. The badge, which
// looks at the sequence alone, is quiet about it until rekordbox's next
// export: two Engine playlists at a path or another title there, two rows
// of a file, a file not on the stick, a folder where a playlist should be,
// a delete held up by what is inside, a tracks folder that cannot be told.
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
        RekordboxSide side = readRekordboxSide(ctx);
        application::settleEngineUpdateTrackKeys(side.tracks, {}, side.facts);
        for (const auto &node : side.facts.enginePlaylists) {
            start.enginePlaylists.emplace(node.path, node.id);
        }
        start.side = asRecord(side);
    } catch (const std::exception &e) {
        start.sideError = e.what();
    }
}

// What a record made from `rekordbox` keeps of the old one beyond the
// items offered (stageSelected's save).
//
// The analysis answers the record holds (#136) stay in it, whether or
// not this save offered their track: nextBaseline keeps only the
// declines of items offered. A key this save answered anew, either
// way, takes the new answer (rekordbox's side: no entry, the two agree
// once it is written).
//
// So do a rating kept as Engine's (keptRatingAnswer) and the mark of a
// comment Seabass wrote (seabassCommentMarker), #108, and of a genre it
// wrote (seabassGenreMarker), #370, but only while rekordbox still holds
// the value they stand for: the stars written back, the comment or genre
// written. A track this save did not offer has
// rekordbox and Engine level, so a rekordbox value that moved on means
// both did; the entry would only hold the record at the old value
// (nextBaseline keeps a declined item's recorded value), and a later
// change of either side would then read as both. Dropped, the record
// takes the value both now have. A question left open is offered and
// not applied, and nextBaseline carries its entry by itself.
void carryRememberedAnswers(const std::string &stickRoot, const std::vector<domain::Track> &rekordbox,
                            const domain::RekordboxBaseline *baseline, const std::set<std::string> &applied,
                            std::map<std::string, std::string> &declined, const BaselineKeyFunction &pathKeyOf)
{
    const auto stickRelativeOf = [&](const std::string &filePath) {
        return baselineStickRelativePath(stickRoot, filePath);
    };
    std::map<std::string, const domain::Track *> rekordboxNow;  // by pathKey, built when first needed
    const auto rekordboxTrack = [&](const std::string &itemKey) -> const domain::Track * {
        if (rekordboxNow.empty()) {
            for (const auto &track : rekordbox) {
                rekordboxNow.emplace(pathKeyOf(stickRelativeOf(track.filePath)), &track);
            }
        }
        const auto parsed = domain::parseItemKey(itemKey);
        const auto it = parsed ? rekordboxNow.find(parsed->pathKey) : rekordboxNow.end();
        return it == rekordboxNow.end() ? nullptr : it->second;
    };
    // A genre's key is outside parseItemKey's grammar (#368).
    const std::string genreHead = domain::genreItemKey({});
    const auto rekordboxGenreTrack = [&](const std::string &itemKey) -> const domain::Track * {
        (void)rekordboxTrack(itemKey);  // builds rekordboxNow
        const auto it = rekordboxNow.find(itemKey.substr(genreHead.size()));
        return it == rekordboxNow.end() ? nullptr : it->second;
    };
    if (baseline) {
        for (const auto &[key, state] : baseline->declined) {
            bool remembered = key.rfind("analysis:", 0) == 0;
            if (state.rfind("kept ", 0) == 0) {
                const domain::Track *now = rekordboxTrack(key);
                const auto stars = now ? domain::effectiveRating(now->rating) : std::nullopt;
                const std::string held = stars ? std::to_string(*stars) : std::string("none");
                remembered = now && state.rfind("kept " + held + " over ", 0) == 0;
            } else if (state.rfind("written ", 0) == 0 && key.rfind(genreHead, 0) == 0) {
                const domain::Track *now = rekordboxGenreTrack(key);
                remembered = now && !now->genreUnread && domain::seabassGenreMarker(now->genre) == state;
            } else if (state.rfind("written ", 0) == 0) {
                const domain::Track *now = rekordboxTrack(key);
                remembered = now && domain::seabassCommentMarker(now->comment) == state;
            }
            if (remembered && !declined.count(key) && !applied.count(key)) {
                declined.emplace(key, state);
            }
        }
    }
}

std::string baselineWriter()
{
    return std::string("Seabass ") + version::Number;
}

namespace
{

// The key each file has in `record`, for a save that asks the stick nothing:
// the record may have two files of one normalizedPathKey apart (#474).
BaselineKeyFunction keysOfRecord(const domain::RekordboxBaseline &record)
{
    std::map<std::string, std::string> keys;
    for (const auto &track : record.tracks) {
        if (!track.stickRelativePath.empty() && track.pathKey != baselinePathKey(track.stickRelativePath)) {
            keys.emplace(track.stickRelativePath, track.pathKey);
        }
    }
    return [keys = std::move(keys)](const std::string &relative) {
        const auto it = keys.find(relative);
        return it == keys.end() ? baselinePathKey(relative) : it->second;
    };
}

// recordOriginLedger's work. `inStep`: whether the record has every change
// Seabass made once this returns; as at save start when it comes in.
QString recordSave(SaveContext &ctx, const BaselineAtSaveStart &start, const SaveContext::AfterCommit &after,
                   const std::string &label, bool &inStep)
{
    if (!start.exists && start.notLookedAt.empty()) {
        return {};
    }
    // A genre this save changed is a write the record must follow (#368
    // S3): a new record, then g, and the record counts as written.
    const bool hasWrites = rekordboxWrittenBy(after);
    if (ctx.saveFailed()) {
        return {};  // went back: export.pdb is where it was, and so is the record
    }
    const QString rekordbox = productName(domain::product_names::kRekordbox);
    const QString failed = hasWrites
        ? QStringLiteral("This save's cue, rating, comment and genre writes onto rekordbox could not be recorded in the stick's "
                         "rekordbox baseline (%1). Sync after %2 Export will not know Seabass wrote them, and asks rather "
                         "than restores.")
        : QStringLiteral("The record of this stick's last %2 export could not be moved on with this save (%1). The "
                         "next Sync after %2 Export compares with the older record.");

    const bool wasInStep = std::exchange(inStep, false);  // until the end says otherwise
    // A record that could not be looked at is said when the save had
    // something for it, and nothing is written over it.
    if (!start.notLookedAt.empty()) {
        const auto now = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
        const bool moved = now.librarySequence != start.pdbSequence.value_or(now.librarySequence);
        if (hasWrites || moved) {
            return failed.arg(QStringLiteral("the record or its companion could not be looked at: %1")
                                  .arg(QString::fromStdString(start.notLookedAt)),
                              rekordbox);
        }
        return {};
    }

    // Current at save start: the record follows export.pdb's sequence to
    // where this save left it, whether or not the save wrote a cue, a rating
    // or a comment (a playlist, a folder, an import or a grid copy moves it
    // too, #404). Not current means rekordbox exported in between, and
    // following would hide that export's changes.
    const bool current = start.baselineSequence && start.pdbSequence && *start.baselineSequence == *start.pdbSequence;
    std::optional<std::uint64_t> nowSequence;
    if (current) {
        const auto now = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
        if (!now.hasRekordboxLibrary) {
            return failed.arg(QStringLiteral("export.pdb could not be read after the save"), rekordbox);
        }
        nowSequence = now.librarySequence;
    }
    const std::string stickRoot = ctx.stickRoot();
    std::string error;
    auto baseline = infrastructure::local::readRekordboxBaseline(pathFromUtf8(stickRoot), &error);
    if (!error.empty()) {
        return failed.arg(QString::fromStdString(error), rekordbox);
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
    BaselineKeyFunction pathKeyOf = keysOfRecord(*baseline);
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
            application::settleEngineUpdateTrackKeys(side.tracks, engine, side.facts, start.side ? &*start.side : nullptr);
            // The record's row of a key two tracks share is the one Engine's row is (#490).
            application::settleEngineUpdateTwinRows(side.tracks, engine, side.facts);
            pathKeyOf = application::trackKeyFunction(side.facts.trackKeys);
            PairedRows paired;
            for (const auto &[ours, theirs] : application::engineUpdatePairs(side.tracks, engine, side.facts)) {
                paired.emplace(theirs, ours);
            }
            if (side.facts.baseline) {
                *baseline = *side.facts.baseline;  // folded, as the sides are
            }
            baseline->authorUnknown = !start.inStep;  // the log has this save's own backups by now
            domain::RekordboxBaseline now = asRecord(side);
            fillCuesOfNewTracks(ctx, now, *baseline, side, paired);
            // Under the keys of now, as everything here.
            std::optional<domain::RekordboxBaseline> before;
            if (moved) {
                before = domain::rekeyed(*start.side, pathKeyOf);
            }
            const auto adopted =
                domain::adoptAgreed(*baseline, before ? *before : now, now,
                                    engineAfterSave(side, engine, paired, moved ? &start.enginePlaylists : nullptr),
                                    answersThatHold(side, *baseline));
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
    const auto writes = seabassWritesFor(stickRoot, after.rekordboxWrites, pathKeyOf);
    const auto unlisted = domain::recordSeabassWrites(*baseline, writes, {});

    if (nowSequence) {
        baseline->pdbSequence = *nowSequence;
        sequenceNote = "sequence now " + std::to_string(*nowSequence);
    }
    baseline->recordedAtUnix =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    baseline->writer = baselineWriter();
    // The genres that count now, before the new record makes them stale.
    const auto countedGenres = infrastructure::local::countedGenres(pathFromUtf8(stickRoot));
    std::string genresNote;
    if (!infrastructure::local::writeRekordboxBaseline(
            pathFromUtf8(stickRoot), *baseline, [&](const std::string &path) { ctx.backupOnce(path, label); },
            &error)) {
        return failed.arg(QString::fromStdString(error), rekordbox);
    }
    // Right after the record, always: the one function that writes g.
    std::string genresError;
    const bool genresRecorded = infrastructure::local::rewriteRecordedGenres(
        pathFromUtf8(stickRoot), countedGenres, after.genres,
        [&](const std::string &path) { ctx.backupOnceRemovable(path, label); }, &genresError, &genresNote,
        after.tags ? &*after.tags : nullptr);
    if (!genresRecorded) {
        ctx.log().record("rekordbox baseline: genres not recorded: " + genresError);
    } else if (!genresNote.empty()) {
        ctx.log().record("rekordbox baseline: genres: " + genresNote);
    }
    ctx.log().record("rekordbox baseline: recorded " + std::to_string(writes.size() - unlisted.size())
                     + " of Seabass's own write(s), " + std::to_string(unlisted.size()) + " for tracks it does not list; "
                     + sequenceNote + itemsNote);
    inStep = !baseline->authorUnknown;
    if (!genresRecorded) {
        return QStringLiteral("The genres both libraries agree on could not be recorded with this save (%1). The next "
                              "Sync after %2 Export asks about genres rather than restores them.")
            .arg(QString::fromStdString(genresError), rekordbox);
    }
    return {};
}

// A save with no rekordbox path keeps out of the record (recordSave never
// runs for it), but a genre it wrote into Engine moves what both libraries
// agree on (#368 S3): rekordbox G2, Engine G1 written to G2, then back to
// G1, must leave G2 recorded, or the next Sync takes rekordbox's G2 for a
// change of rekordbox's and ticks it over Engine's G1. So only g is
// written, bound to the record as it stands, which this save did not
// touch. Not when no record is on the stick: nothing to bind to.
QString recordGenresAlone(SaveContext &ctx, const SaveContext::AfterCommit &after, const std::string &label,
                          bool &inStep)
{
    const std::string stickRoot = ctx.stickRoot();
    if (ctx.saveFailed() || !after.genres.changed || stickRoot.empty()) {
        return {};  // without a stick root there is no record to write beside
    }
    const fs::path root = pathFromUtf8(stickRoot);
    std::error_code ec;
    if (!fs::exists(infrastructure::paths::stickRekordboxBaseline(root), ec) && !ec) {
        return {};
    }
    const auto counted = infrastructure::local::countedGenres(root);
    std::string error;
    std::string note;
    if (infrastructure::local::rewriteRecordedGenres(
            root, counted, after.genres, [&](const std::string &path) { ctx.backupOnceRemovable(path, label); },
            &error, &note)) {
        if (!note.empty()) {
            ctx.log().record("rekordbox baseline: genres: " + note);
        }
        return {};
    }
    inStep = false;
    ctx.log().record("rekordbox baseline: genres not recorded: " + error);
    return QStringLiteral("The genres both libraries agree on could not be recorded with this save (%1). The next "
                          "Sync after %2 Export asks about genres rather than restores them.")
        .arg(QString::fromStdString(error), productName(domain::product_names::kRekordbox));
}

}  // namespace

bool rekordboxWrittenBy(const SaveContext::AfterCommit &after)
{
    return !after.rekordboxWrites.empty() || after.genres.changed;
}

QString recordOriginLedger(SaveContext &ctx, const BaselineAtSaveStart &start, const SaveContext::AfterCommit &after,
                           const std::string &label)
{
    bool inStep = start.inStep;
    QString warning;
    try {
        warning = ctx.rekordboxPath().isEmpty() ? recordGenresAlone(ctx, after, label, inStep)
                                                : recordSave(ctx, start, after, label, inStep);
    } catch (const std::exception &e) {
        // A backup hook that throws (the stick full or pulled), or anything
        // else past the commit: the save has landed and must not be called
        // failed. The record is left as it is, and not in step.
        inStep = false;
        ctx.log().record(std::string("rekordbox baseline: not recorded: ") + e.what());
        warning = QStringLiteral("The record of this stick's last %1 export could not be moved on with this save (%2). "
                                 "The next Sync after %1 Export compares with the older record.")
                      .arg(productName(domain::product_names::kRekordbox), QString::fromStdString(e.what()));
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

void logRecordInStep(SaveContext &ctx, const BaselineAtSaveStart &start, bool wentBack, bool nothingRun)
{
    const std::string stickRoot = ctx.stickRoot();
    if (stickRoot.empty()) {
        return;
    }
    // Cancelled before its first change, the save wrote nothing and its
    // record step never ran: the record is as the save found it, as after a
    // save that went back. Not what an undo that never landed noted either.
    const bool asFound = ctx.saveFailed() || nothingRun;
    const bool inStep = asFound ? wentBack && start.inStep : ctx.recordInStep();
    if (!inStep || !infrastructure::local::savedSinceRecordInStep(pathFromUtf8(stickRoot))) {
        return;  // the last also for a save that took no backup, which nothing needs to be said of
    }
    std::string line = infrastructure::local::RecordInStepLogLine;
    // Of a click saved in two halves, an undo takes back both: what counts
    // is how the first found the record, and its line says that.
    if (asFound || ctx.undoneWithTheSaveBefore() ? start.inStepBefore : start.inStep) {
        line += infrastructure::local::RecordInStepBefore;
    }
    ctx.log().record(line);
}

}  // namespace seabass::gui
