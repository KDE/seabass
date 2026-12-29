// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/remove_junk_cue_change.hpp"

#include <algorithm>
#include <cmath>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "domain/junk_cue.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// Two cues are the same cue when they are the same kind at the same
// place with the same pad number. Position alone is not enough: a hot
// cue and a memory cue can sit on the same millisecond, and only one of
// them was listed. The place to half a millisecond: an Engine cue's is
// worked out again at save time.
bool sameCue(const domain::CuePoint &a, const domain::CuePoint &b)
{
    return a.kind == b.kind && a.hotCueNumber == b.hotCueNumber && a.isLoop == b.isLoop
        && std::abs(a.positionMs - b.positionMs) < 0.5;
}

// `cues` without the strays the scan saw on `track`: the ones in the first
// second, the rule the finder uses (domain::JunkCueFinder), and those of
// `alsoRemove`, which that rule cannot see (a clustered hot cue sits past
// the first second). Any other cue stays, one put on since the scan too.
// How many of the scan's strays `cues` does not have: listedNotIn().
std::vector<domain::CuePoint> cuesWithoutJunk(std::vector<domain::CuePoint> cues, const domain::Track &track,
                                              const std::vector<domain::CuePoint> &alsoRemove)
{
    std::erase_if(cues, [&](const domain::CuePoint &cue) {
        const auto same = [&cue](const domain::CuePoint &other) { return sameCue(cue, other); };
        // Engine's memory cue is the player's CUE point, which the finder
        // never lists (#61).
        const bool enginesCuePoint =
            track.format == "engine" && cue.kind == domain::CuePoint::Kind::Memory && cue.positionMs >= 0.0;
        return (!enginesCuePoint
                && std::any_of(track.cues.begin(), track.cues.end(),
                               [&](const domain::CuePoint &seen) { return domain::isJunkCue(seen) && same(seen); }))
            || std::any_of(alsoRemove.begin(), alsoRemove.end(), same);
    });
    return cues;
}

// Whether the scan had no rate to place the Engine row's cues at: they were
// read at a guess, or lie at 0:00, which is there at any rate.
bool readWithoutARate(const domain::Track &track)
{
    return track.format == "engine" && track.cueRateUnverified
        && std::all_of(track.cues.begin(), track.cues.end(), [&](const domain::CuePoint &cue) {
               return cue.guessedRateOf || (cue.isLoop ? cue.loopEndMs : cue.positionMs) <= track.cueTimelineShiftMs;
           });
}

int listedNotIn(const std::vector<domain::CuePoint> &cues, const domain::Track &track,
                const std::vector<domain::CuePoint> &alsoRemove)
{
    const std::vector<domain::CuePoint> kept = cuesWithoutJunk(track.cues, track, alsoRemove);
    const auto has = [](const std::vector<domain::CuePoint> &in, const domain::CuePoint &cue) {
        return std::any_of(in.begin(), in.end(), [&](const domain::CuePoint &other) { return sameCue(cue, other); });
    };
    return static_cast<int>(std::count_if(track.cues.begin(), track.cues.end(), [&](const domain::CuePoint &seen) {
        return !has(kept, seen) && !has(cues, seen);
    }));
}

// The writer of one save's stray-cue removals for one format.
struct JunkCueWriterContext
{
    JunkCueWriterContext(const QString &format, const QString &path, SaveContext &ctx)
    {
        std::string root = path.toStdString();
        if (format == "rekordbox") {
            // export.pdb is deliberately NOT backed up here: cue data lives
            // entirely in the per-track ANLZ files and this path never
            // writes export.pdb (see RekordboxCueWriter's own header). The
            // OneLibrary mirror below IS written, so it is what needs the
            // backup -- without it Undo restored the analysis file and left
            // the mirror holding the removed cue.
            rekordbox = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(
                root, sharedAnlzPathIndex(ctx, path));
            hasOneLibrary = infrastructure::onelibrary::OneLibraryCueWriter::existsFor(root);
            if (hasOneLibrary) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), "junk-cue-cleanup");
            }
        } else if (format == "engine") {
            // Through the save's shared FormatWriteSession for this
            // database, like RepairIssueChange: Library Health stages
            // both kinds of change into one save, and when the repairs
            // moved m.db to a scratch copy, junk-cue writes made straight
            // to the stick were overwritten by the scratch's commit.
            engineSession = &sharedFormatWriteSession(ctx, "engine", root, 0, "junk-cue-cleanup");
            engine = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(engineSession->writeRoot());
            // The scratch copy holds the database, not the audio.
            engine->setAudioRoot(engineSession->realRoot());
            useSaveLeadIns(ctx, *engine, engineSession->realRoot());
        } else {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), "junk-cue-cleanup");
            // The save's shared writer, not one of this change's own: a
            // second instance against the same database pays another key
            // derivation, trips its own staleness guard, and is never
            // checkpointed -- its rows reach the file only when SQLite
            // folds the log at close.
            oneLibrary = &sharedOneLibraryWriter(ctx, root);
        }
    }

    std::unique_ptr<infrastructure::rekordbox::RekordboxCueWriter> rekordbox;
    std::unique_ptr<infrastructure::engine::LibdjinteropEngineCueWriter> engine;
    FormatWriteSession *engineSession = nullptr;
    // Owned by the save (SaveContext::shared), not by this context.
    infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
    bool hasOneLibrary = false;
};

}  // namespace

RemoveJunkCueChange::RemoveJunkCueChange(QString path, domain::Track track,
                                         std::vector<domain::CuePoint> alsoRemove)
    : m_path(std::move(path)), m_track(std::move(track)), m_alsoRemove(std::move(alsoRemove))
{
}

QString RemoveJunkCueChange::id() const
{
    return "junk:" + junkKeyFor(m_track);
}

QString RemoveJunkCueChange::owner() const
{
    return QStringLiteral("library-health");
}

QString RemoveJunkCueChange::description() const
{
    return QStringLiteral("Remove the cue at 0:00 from \"%1\"").arg(QString::fromStdString(m_track.title));
}

QString RemoveJunkCueChange::verb() const
{
    return QStringLiteral("removed");
}

QString RemoveJunkCueChange::unit() const
{
    return QStringLiteral("cues");
}

int RemoveJunkCueChange::unitsWritten() const
{
    return static_cast<int>(m_track.cues.size() - cuesWithoutJunk(m_track.cues, m_track, m_alsoRemove).size());
}

int RemoveJunkCueChange::unitsSkipped() const
{
    return m_notFound;
}

QStringList RemoveJunkCueChange::formatsTouched() const
{
    return {QString::fromStdString(m_track.format)};
}

// Known before the save runs: the analysis file for this track, plus the
// catalog its format writes. The same paths apply() would have backed up
// one at a time, so this only moves when it happens -- everything before
// the first overwrite instead of interleaved with it.
//
// export.pdb is deliberately absent, as in apply(): cue data lives in the
// per-track ANLZ files and this path never writes it.
std::vector<BackupTarget> RemoveJunkCueChange::filesToBackup(SaveContext &ctx) const
{
    // Cues only: this path never writes export.pdb (see
    // RekordboxCueWriter's own header), so the catalog must not be named.
    std::vector<BackupTarget> targets;
    for (const auto &file : filesWrittenFor(WriteScope{.catalogRows = false, .oneLibraryMirror = true}, {m_track.format, m_track.sourceId}, m_path, ctx)) {
        targets.push_back({file, "junk-cue-cleanup"});
    }
    return targets;
}

ChangeOutcome RemoveJunkCueChange::apply(SaveContext &ctx)
{
    const QString format = QString::fromStdString(m_track.format);
    std::string root = m_path.toStdString();
    JunkCueWriterContext &w = ctx.shared<JunkCueWriterContext>(
        "junk:" + m_track.format, [&]() { return std::make_unique<JunkCueWriterContext>(format, m_path, ctx); });
    // A damaged analysis file would make the writer throw and fail the
    // whole save: leave this track alone, before anything is recorded or
    // written for it (cueFilesDamaged()). Its files were backed up already,
    // with every change's filesToBackup(), before the first change applied.
    if (cueFilesDamaged(ctx, m_track.format, m_path, m_track.sourceId)) {
        noteDamagedCueFiles(ctx, m_track.title.empty() ? m_track.filename : m_track.title, m_track.format,
                            m_track.sourceId, "junk-cue");
        return ChangeOutcome::leaveAlone();
    }
    // From the cues the track has now: an earlier change of this save may
    // have written others than the scan saw (#264).
    // Removing a cue places none: without a rate the row is read as the scan
    // read it, and the others go back at their own samples (#433).
    const std::optional<double> anyRate = readWithoutARate(m_track)
        ? std::optional<double>(infrastructure::engine::FallbackSampleRate) : std::nullopt;
    std::vector<domain::CuePoint> cuesNow;
    if (anyRate) {
        cuesNow = w.engine->storedCues(m_track.sourceId, anyRate).value_or(m_track.cues);
        infrastructure::engine::shiftCuePositions(cuesNow, m_track.cueTimelineShiftMs);
    } else {
        cuesNow = cuesOnStickNow(ctx, root, m_track, w.engine.get()).value_or(m_track.cues);
    }
    std::vector<domain::CuePoint> remainingCues = cuesWithoutJunk(cuesNow, m_track, m_alsoRemove);
    // One that was not where the scan saw it when the save began is not
    // removed by it, and the summary counts it as skipped.
    m_notFound = listedNotIn(cuesBeforeSave(ctx, m_track, cuesNow), m_track, m_alsoRemove);
    if (m_notFound > 0) {
        ctx.log().record("junk-cue: " + std::to_string(m_notFound) + " of " + std::to_string(unitsWritten())
                         + " listed cue(s) of \"" + m_track.title + "\" (id=" + m_track.sourceId
                         + ") not found where the scan saw them");
        const std::string &name = m_track.title.empty() ? m_track.filename : m_track.title;
        ctx.addSummaryNote(QStringLiteral("\"%1\" on %2: %3 of its %4 listed cue(s) were not removed. They are no "
                                          "longer where the scan found them.")
                               .arg(QString::fromStdString(name), formatLabel(m_track.format))
                               .arg(m_notFound)
                               .arg(unitsWritten()));
    }
    if (m_notFound >= unitsWritten() && remainingCues.size() == cuesNow.size()) {
        return ChangeOutcome::skip();
    }

    if (format == "rekordbox") {
        const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
        const uint32_t trackId = static_cast<uint32_t>(std::stoul(m_track.sourceId));
        auto analyzePath = pathIndex ? pathIndex->pathFor(trackId)
                                     : infrastructure::rekordbox::findAnlzPathForTrackId(root, trackId);
        const std::vector<std::string> written =
            analyzePath ? infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath) : std::vector<std::string>{};
        for (const auto &file : written) {
            ctx.backupOnce(file, "junk-cue-cleanup");
        }
        w.rekordbox->writeHotCues(m_track.sourceId, remainingCues);
        // export.pdb and exportLibrary.db are one library in two formats,
        // so a cue removed from one and not the other is a library that
        // disagrees with itself. This used to be logged and the change
        // reported success: the page said the junk cue was gone while a
        // player reading Device Library Plus still showed it, and Undo
        // offered nothing, because nothing had failed. AddCueChange was
        // fixed for exactly this (see its own comment) and this is the
        // same write; failing here also takes the DeviceLibrary half back
        // out, because the save loop restores every file this change
        // declared.
        //
        // A file OneLibrary does not list is not a disagreement: there is
        // no Device Library Plus copy to keep in step, and the mirror
        // finds no row to write rather than failing -- 635 of 1118 tracks
        // on a real stick are in that position and none of them is a
        // failure.
        //
        // Only into the OneLibrary rows naming the analysis files just
        // written, whatever path they store (mirrorIntoRowsSharingFiles()):
        // a row of the same file naming files of its own holds cues of its
        // own, which this list would go over.
        if (w.hasOneLibrary && !m_track.filePath.empty()) {
            try {
                mirrorIntoRowsSharingFiles(ctx, sharedOneLibraryWriter(ctx, root), root, m_track.filePath, written,
                                           remainingCues, {}, "junk-cue", "junk-cue-cleanup");
            } catch (const std::exception &e) {
                ctx.log().record(std::string("junk-cue: OneLibrary cue mirror failed: ") + e.what());
                return ChangeOutcome::failure(
                    QStringLiteral("Could not remove the cue from Device Library Plus: %1. The save stops here "
                                   "and puts back what this change wrote, so DeviceLibrary and Device Library "
                                   "Plus stay in agreement.")
                        .arg(QString::fromUtf8(e.what())));
            }
        }
    } else if (format == "engine") {
        if (anyRate) {
            infrastructure::engine::shiftCuePositions(remainingCues, -m_track.cueTimelineShiftMs);
            w.engine->writeEngineStoredCues(m_track.sourceId, remainingCues, anyRate);
        } else {
            w.engine->writeHotCues(m_track.sourceId, remainingCues);
        }
        w.engineSession->noteItemApplied();
    } else if (format == "onelibrary") {
        // The row listed (its sourceId is its content id) and the rows
        // naming its analysis file, never another row of the file.
        writeOneLibraryRow(*w.oneLibrary, std::stoll(m_track.sourceId), remainingCues);
    } else {
        return ChangeOutcome::failure("Unknown library format: " + format);
    }
    ctx.log().record("junk-cue: removed " + std::to_string(cuesNow.size() - remainingCues.size()) + " cue(s) from \"" + m_track.title + "\" (id=" + m_track.sourceId + ")");
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> RemoveJunkCueChange::rowsByNumber() const
{
    return numberedRowsOf(m_track, QString::fromStdString(m_track.format), m_path);
}

}  // namespace seabass::gui
