// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/sync_plan_change.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <type_traits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using domain::SyncPlan;

namespace
{

// The writer for one target catalog in one save, created by the first
// SyncPlanChange that needs it and shared by the rest
// (SaveContext::shared): the catalog's database is backed up once, and a
// big batch against Engine/OneLibrary goes through FormatWriteSession's
// scratch copy. rekordbox cue writes go to small per-track .ANLZ files
// (backed up per item by the change), so its hint is 0: never scratch.
struct SyncFormatWriter
{
    SyncFormatWriter(const std::string &format, const std::string &catalogPath, int itemCountHint, SaveContext &ctx,
                     const infrastructure::rekordbox::AnlzPathIndex *pathIndex)
        : session(sharedFormatWriteSession(ctx, format, catalogPath,
                                            format == "rekordbox" ? 0 : itemCountHint, "sync"))
    {
        if (format == "rekordbox") {
            rekordbox = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(session.realRoot(),
                                                                                            pathIndex);
            // A pad the sync creates in rekordbox that rekordbox did not
            // have gets the source's cue name and colour with it; a pad
            // rekordbox already has keeps its own name (#335), unless the DJ
            // picked the other side's or it has none of the DJ's (#549).
            // This writer is shared by every sync change of the save, all of
            // which want the same, so it is set here once.
            rekordbox->setNamesNewCues(true);
            rekordbox->setKeepsTypedNames(true);
        } else if (format == "engine") {
            engine = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(session.writeRoot());
            // The scratch copy holds the database, not the audio.
            engine->setAudioRoot(session.realRoot());
            useSaveLeadIns(ctx, *engine, session.realRoot());
        } else {
            // The save's one writer for this database, not a private
            // instance. This branch and the rekordbox branch's mirror
            // (sharedOneLibraryWriter at the write site below) can both
            // run in one save on a stick carrying both catalogs, and two
            // instances against one exportLibrary.db make the second
            // throw as soon as SQLite folds the first's commits into the
            // file -- the very thing sharedOneLibraryWriter exists to
            // stop. realStickRoot is passed explicitly because
            // writeRoot() may be a scratch copy whose parent is a temp
            // directory, and content.path lookups need the real stick.
            oneLibrary = &sharedOneLibraryWriter(ctx, session.writeRoot(),
                                                  pathToUtf8(pathFromUtf8(catalogPath).parent_path()));
        }
    }

    // The save's session for this database, shared with every
    // other change that writes it -- see sharedFormatWriteSession().
    FormatWriteSession &session;
    std::unique_ptr<infrastructure::rekordbox::RekordboxCueWriter> rekordbox;
    std::unique_ptr<infrastructure::engine::LibdjinteropEngineCueWriter> engine;
    // Owned by the save (SaveContext::shared), not by this context.
    infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
};

// A rekordbox catalog's rows, read once a save, whose cues a check reads
// again from the analysis files when it asks (fillCues), so it sees what
// earlier changes of the same save wrote.
template <class Reader>
struct RowsAsNow
{
    // The live catalog, never a read copy: a save checking what it writes
    // (#110). A rekordbox reader reads export.pdb itself.
    explicit RowsAsNow(const std::string &catalogPath) : reader(makeReader(catalogPath)), rows(reader.readTracks()) {}
    static Reader makeReader(const std::string &catalogPath)
    {
        if constexpr (std::is_same_v<Reader, infrastructure::onelibrary::OneLibraryReader>) {
            return Reader(catalogPath, infrastructure::ReadFor::Writing);
        } else {
            // A row is looked up by its id, and a track entry left out
            // (#508) has none here: the others' cues are read past it.
            Reader reader(catalogPath);
            reader.setTolerateDamagedEntries(true);
            return reader;
        }
    }
    std::optional<std::vector<domain::CuePoint>> cuesOf(const std::string &sourceId)
    {
        for (const domain::Track &row : rows) {
            if (row.sourceId == sourceId) {
                std::vector<domain::Track> one{row};
                reader.fillCues(one);
                return one.front().cues;
            }
        }
        return std::nullopt;
    }
    Reader reader;
    std::vector<domain::Track> rows;
};

// What `ask` gets from the save's Engine writer, else from one opened for
// this and closed again: a connection held across the save would keep m.db
// open while a batch written through the scratch copy is renamed over it,
// which Windows refuses, and the whole save would go back.
template <class Ask>
auto askEngine(SaveContext &ctx, const std::string &catalogPath, Ask ask)
{
    if (auto *writer = ctx.sharedIfPresent<SyncFormatWriter>("sync:engine"); writer && writer->engine) {
        return ask(*writer->engine);
    }
    infrastructure::engine::LibdjinteropEngineCueWriter opened(catalogPath);
    useSaveLeadIns(ctx, opened, catalogPath);
    return ask(opened);
}

// A track's cues as its catalog holds them now: Engine's on its own
// timeline, through the save's Engine writer when this save has one (its
// scratch copy included), else read from the library; rekordbox's and
// OneLibrary's from the analysis files. Nothing when the row cannot be
// found or read; with `damagedThrows`, an Engine row with a damaged cue
// blob throws DamagedEngineRowError instead (the save's own answer for it).
// One whose cues are at a rate nobody knows always throws (#433).
std::optional<std::vector<domain::CuePoint>> cuesNow(SaveContext &ctx, const domain::Track &track,
                                                     const std::string &catalogPath, bool damagedThrows = false)
{
    try {
        if (track.format == "engine") {
            return askEngine(ctx, catalogPath, [&](auto &engine) { return engine.storedCues(track.sourceId); });
        }
        const domain::Track &target = track;
        if (target.format == "rekordbox") {
            using Rows = RowsAsNow<infrastructure::rekordbox::KaitaiRekordboxReader>;
            return ctx.shared<Rows>("sync:as-now:rekordbox", [&]() { return std::make_unique<Rows>(catalogPath); })
                .cuesOf(target.sourceId);
        }
        using Rows = RowsAsNow<infrastructure::onelibrary::OneLibraryReader>;
        return ctx.shared<Rows>("sync:as-now:onelibrary", [&]() { return std::make_unique<Rows>(catalogPath); })
            .cuesOf(target.sourceId);
    } catch (const infrastructure::engine::UnknownEngineRateError &) {
        throw;
    } catch (const infrastructure::engine::DamagedEngineRowError &) {
        if (damagedThrows) {
            throw;
        }
        return std::nullopt;
    } catch (const std::exception &) {
        return std::nullopt;  // unreadable is not "as read": nothing is written
    }
}

constexpr double AsReadWithinMs = 1.0;

// `cues` of `track` on the timeline its catalog stores them on: Engine's
// were read onto rekordbox's, by the shift the reader added.
std::vector<domain::CuePoint> asStored(const domain::Track &track, std::vector<domain::CuePoint> cues)
{
    if (track.format == "engine") {
        for (domain::CuePoint &cue : cues) {
            cue.positionMs -= track.cueTimelineShiftMs;
            if (cue.isLoop) {
                cue.loopEndMs -= track.cueTimelineShiftMs;
            }
        }
    }
    return cues;
}

// Whether `now` is still what was read for `track`.
bool sameCuesAsReadFor(const domain::Track &track, const std::vector<domain::CuePoint> &now)
{
    return domain::sameCuesAsRead(asStored(track, track.cues), now, AsReadWithinMs, !track.cueRateUnverified);
}

// Whether every one of `cues` (of `track`, as read) is still in `now`.
bool stillHolds(const domain::Track &track, const std::vector<domain::CuePoint> &cues,
                const std::vector<domain::CuePoint> &now)
{
    for (const domain::CuePoint &cue : asStored(track, cues)) {
        const bool held = std::any_of(now.begin(), now.end(), [&](const domain::CuePoint &n) {
            return n.kind == cue.kind && n.hotCueNumber == cue.hotCueNumber && n.isLoop == cue.isLoop
                && (track.cueRateUnverified
                    || (std::abs(n.positionMs - cue.positionMs) <= AsReadWithinMs
                        && (!cue.isLoop || std::abs(n.loopEndMs - cue.loopEndMs) <= AsReadWithinMs)));
        });
        if (!held) {
            return false;
        }
    }
    return true;
}

// Sync's rule where it cannot know: "\"<title>\" was left alone: ..." in
// the summary and a line in the log, and nothing written for the track.
// `rowsUnread`: the rows of the file could not be read at all, rather
// than read and found to hold analysis files of their own.
ChangeOutcome leftAloneAsUnknown(SaveContext &ctx, const domain::Track &tgt, const std::string &why,
                                 bool rowsUnread = false)
{
    const QString title = QString::fromStdString(tgt.title.empty() ? tgt.filename : tgt.title);
    // Named as the page and this change's other notes name the library
    // (formatLabel()). Nothing on the stick was changed for the track.
    if (rowsUnread) {
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: the rows %2 lists its file under could not be read, "
                                          "and Sync cannot tell which of them these cue points belong to. "
                                          "Nothing of the track was changed.")
                               .arg(title, formatLabel("onelibrary")));
    } else {
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: %2 lists its file under another row with analysis "
                                          "files of its own, and Sync cannot tell whether these cue points belong "
                                          "there too. Nothing of the track was changed.")
                               .arg(title, formatLabel("onelibrary")));
    }
    ctx.log().record("sync: left track id=" + tgt.sourceId + " on " + tgt.format + " alone: " + why
                     + "; Sync cannot tell whether the cues belong there too");
    return ChangeOutcome::leaveAlone();
}

// A pulled stick can leave an analysis file empty or damaged, and the
// writer would throw on it and fail the whole save with a raw error.
// Leave the track alone and name it, before anything is written, backed
// up or recorded for it. Only a file that is there, opens and reads but
// is no valid analysis file is damaged this way: one that is missing or
// cannot be opened is not, and is left to the writer, which throws and
// fails the save.
ChangeOutcome leaveAloneDamagedCueFiles(SaveContext &ctx, const domain::Track &tgt)
{
    noteDamagedCueFiles(ctx, tgt.title.empty() ? tgt.filename : tgt.title, tgt.format, tgt.sourceId, "sync");
    return ChangeOutcome::leaveAlone();
}

}  // namespace

SyncPlanChange::SyncPlanChange(QString rekordboxPath, QString enginePath, SyncPlan plan, int itemCountHint)
    : m_rekordboxPath(std::move(rekordboxPath)),
      m_enginePath(std::move(enginePath)),
      m_plan(std::move(plan)),
      m_itemCountHint(itemCountHint)
{
}

SyncPlanChange::~SyncPlanChange() = default;

void SyncPlanChange::setAnalysisRider(std::unique_ptr<PendingChange> rider)
{
    m_rider = std::move(rider);
}

const domain::Track &SyncPlanChange::target() const
{
    return m_plan.direction == SyncPlan::Direction::ToB ? m_plan.match.trackB : m_plan.match.trackA;
}

const domain::Track &SyncPlanChange::source() const
{
    return m_plan.direction == SyncPlan::Direction::ToB ? m_plan.match.trackA : m_plan.match.trackB;
}

QString SyncPlanChange::id() const
{
    return "sync:" + QString::fromStdString(target().format) + ":" + QString::fromStdString(target().sourceId);
}

QString SyncPlanChange::description() const
{
    return QStringLiteral("Copy %1 from %2 \"%3\" to %4")
        .arg(describeCues(domain::copiedCuesOf(m_plan)), formatLabel(source().format), QString::fromStdString(source().title),
             formatLabel(target().format));
}

// The track, as the page lists it: the progress dialog names what is
// being written, one line that does not change the dialog's size.
QString SyncPlanChange::subject() const
{
    const domain::Track &track = source();
    const QString title = QString::fromStdString(track.title.empty() ? track.filename : track.title);
    return track.artist.empty() ? title : title + QStringLiteral(", ") + QString::fromStdString(track.artist);
}

QString SyncPlanChange::verb() const
{
    return QStringLiteral("synchronised");
}

QString SyncPlanChange::unit() const
{
    return QStringLiteral("tracks");
}

QStringList SyncPlanChange::formatsTouched() const
{
    return {QString::fromStdString(target().format)};
}

// Only the target is written; the source is read. A rekordbox target also
// writes the OneLibrary copy of that same library -- see apply().
std::vector<BackupTarget> SyncPlanChange::filesToBackup(SaveContext &ctx) const
{
    const domain::Track &tgt = target();
    const QString path = tgt.format == "engine" ? m_enginePath : m_rekordboxPath;
    if (path.isEmpty()) {
        return {};  // apply() reports the missing catalog path
    }
    std::vector<BackupTarget> targets;
    const WriteScope scope{.cueData = true, .catalogRows = false, .oneLibraryMirror = true};
    for (const auto &file : filesWrittenFor(scope, {tgt.format, tgt.sourceId}, path, ctx)) {
        targets.push_back({file, "sync"});
    }
    if (!cueOriginsMovedBy().empty()) {
        if (auto origins = cueOriginsBackupTarget(path.toStdString(), tgt, "sync")) {
            targets.push_back(*origins);
        }
    }
    // The rider's (its kept analysis and the ledger), each file once: the
    // database is this change's already.
    if (m_rider) {
        for (auto &target : m_rider->filesToBackup(ctx)) {
            const bool declared = std::any_of(targets.begin(), targets.end(),
                                              [&](const BackupTarget &t) { return t.file == target.file; });
            if (!declared) {
                targets.push_back(std::move(target));
            }
        }
    }
    return targets;
}

void SyncPlanChange::beforeSave(SaveContext &ctx)
{
    if (m_rider) {
        m_rider->beforeSave(ctx);
    }
    m_leftAloneSinceChosen = false;
    m_asReadAtStart.reset();
    if (!m_checkTargetAsRead) {
        return;
    }
    // Both sides: the target is written over, and what goes onto it is
    // the source's cues as they were read. No writer of the save is open
    // yet, so cuesNow() reads each library as the stick holds it.
    const domain::Track &tgt = target();
    const domain::Track &src = source();
    const std::string targetPath = (tgt.format == "engine" ? m_enginePath : m_rekordboxPath).toStdString();
    const std::string sourcePath = (src.format == "engine" ? m_enginePath : m_rekordboxPath).toStdString();
    AsRead found;
    if (!targetPath.empty()) {
        std::optional<std::vector<domain::CuePoint>> targetNow;
        try {
            targetNow = cuesNow(ctx, tgt, targetPath, true);
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            // An unknown rate (UnknownEngineRateError) among them, kept as
            // what it is.
            found.unreadableRow = std::current_exception();
        }
        if (!found.unreadableRow) {
            found.target = targetNow && sameCuesAsReadFor(tgt, *targetNow)
                ? SinceStaged::Same
                : whyCuesNotAsRead(ctx, targetPath, tgt, targetNow);
        }
    }
    if (!sourcePath.empty() && !found.unreadableRow) {
        // A damaged source blob reads as unreadable (cuesNow()); a rate
        // nobody knows throws, kept for apply() as the target's is.
        std::optional<std::vector<domain::CuePoint>> sourceNow;
        try {
            sourceNow = cuesNow(ctx, src, sourcePath);
        } catch (const infrastructure::engine::UnknownEngineRateError &) {
            found.unreadableRow = std::current_exception();
        }
        const std::optional<std::vector<domain::CuePoint>> copied = sourceCuesCopied();
        const bool sourceAsRead =
            sourceNow && (copied ? stillHolds(src, *copied, *sourceNow) : sameCuesAsReadFor(src, *sourceNow));
        if (!found.unreadableRow) {
            found.source = sourceAsRead ? SinceStaged::Same : whyCuesNotAsRead(ctx, sourcePath, src, sourceNow);
        }
    }
    m_asReadAtStart = found;
}

// The rekordbox target's whole set is the plan's cues, which apply()
// hands its writer (and the OneLibrary mirror) as they are. A track with
// no file to name has nothing the baseline could key it on.
std::vector<RekordboxWrite> SyncPlanChange::rekordboxWrites() const
{
    const domain::Track &tgt = target();
    if ((tgt.format != "rekordbox" && tgt.format != "onelibrary") || tgt.filePath.empty()) {
        return {};
    }
    // With rekordbox's cues as staged where the save made sure they were
    // still there (setCheckTargetAsRead()): a memory cue the plan keeps that
    // an export brought back is not the write's (#560). Unchecked, nobody
    // knows what rekordbox had, and the record goes by its own cues.
    std::optional<std::vector<domain::CuePoint>> before;
    if (m_checkTargetAsRead) {
        before = tgt.cues;
    }
    return {RekordboxWrite{tgt.filePath, m_plan.cuesToApply, std::nullopt, std::nullopt, std::nullopt, before}};
}

std::string SyncPlanChange::logLine() const
{
    const domain::Track &tgt = target();
    const domain::Track &src = source();
    return "sync: copied cues (" + describeCues(domain::copiedCuesOf(m_plan)).toStdString() + ") from " + src.format
        + " track \"" + src.title + "\" (id=" + src.sourceId + ") to " + tgt.format + " track id=" + tgt.sourceId;
}

ChangeOutcome SyncPlanChange::apply(SaveContext &ctx)
{
    const domain::Track &tgt = target();
    const std::string &targetFormat = tgt.format;
    // rekordbox and OneLibrary share the same PIONEER root/path.
    QString path = targetFormat == "engine" ? m_enginePath : m_rekordboxPath;
    if (path.isEmpty()) {
        return ChangeOutcome::failure("No " + formatLabel(targetFormat) + " catalog path is known for this stick.");
    }
    std::string catalogPath = path.toStdString();
    // The analysis-path index is a rekordbox thing: building it for an
    // Engine target looked for export.pdb under the Engine Library and
    // logged a failure on every sync onto Engine.
    SyncFormatWriter &writer = ctx.shared<SyncFormatWriter>("sync:" + targetFormat, [&]() {
        return std::make_unique<SyncFormatWriter>(targetFormat, catalogPath, m_itemCountHint, ctx,
                                                 targetFormat == "rekordbox" ? sharedAnlzPathIndex(ctx, path)
                                                                             : nullptr);
    });

    // Two looks at both sides, for setCheckTargetAsRead(). The first was
    // taken in beforeSave(), before anything of the save was written: what
    // it found says what changed on the stick since the read, in its own
    // words (a damaged Engine row, a track changed since it was chosen).
    // The second is taken here, just before the write, for a change that
    // does not setLeftAloneAsChosen(): it finds what an earlier change of
    // this same save wrote onto either side. A sync and a cue offset repair
    // of one track, each read before the other wrote, would otherwise put
    // the cues the first read back over what the first wrote, and say
    // nothing (the first look, taken before either wrote, finds both as
    // read). A change of Sync after Rekordbox Export, which does set
    // setLeftAloneAsChosen(), takes only the first look. That page stages
    // two cue writes of one track in one save on purpose: the track's
    // other cue write, then the person's answer to a conflict over its
    // cues, under an id of its own (":answer:", cueChanges in
    // RekordboxExportSyncController::stageSelected()), last, so that the
    // complete set it chose is written over the first. A second look here
    // would take the page's own first write for a change on the stick and
    // leave the person's answer alone (stale_cues_after_return_exportanswer).
    const bool looksAgainBeforeWrite = m_checkTargetAsRead && !m_leftAloneAsChosen;
    if (m_checkTargetAsRead && (m_asReadAtStart || m_leftAloneAsChosen)) {
        // Read in beforeSave(); a change of Sync after Rekordbox Export
        // saved without it (none today) finds nothing as read and writes
        // nothing. Any other has the second look below, which reads both
        // sides itself.
        const AsRead found = m_asReadAtStart.value_or(AsRead{});
        // A damaged Engine row, or one at a rate nobody knows, is the
        // save's own case, said as one: not as a track that changed since it
        // was chosen. Thrown as it was thrown, so an unknown rate is not
        // called damaged.
        if (found.unreadableRow) {
            std::rethrow_exception(found.unreadableRow);
        }
        const domain::Track &src = source();
        if (found.target != SinceStaged::Same || found.source != SinceStaged::Same) {
            // Which side, and why: one whose cues are not known (damaged,
            // gone, unreadable) before one that holds other cues than were
            // read, as only a track read whole on both sides can be shown
            // and chosen again.
            const auto unknown = [](SinceStaged side) {
                return side != SinceStaged::Same && side != SinceStaged::Changed;
            };
            const bool ofTarget = unknown(found.target) || (found.target != SinceStaged::Same && !unknown(found.source));
            const domain::Track &side = ofTarget ? tgt : src;
            const SinceStaged since = ofTarget ? found.target : found.source;
            const QString nothingCopied = ofTarget ? QString() : QStringLiteral("Nothing was copied from it.");
            // One wording for both pages it is staged from.
            noteChangedSinceStaged(ctx, side, since, QStringLiteral("cues"), "sync", nothingCopied);
            if (m_leftAloneAsChosen) {
                m_leftAloneSinceChosen = true;
                return ChangeOutcome::leaveAlone(leftAloneReason(since));
            }
            return ChangeOutcome::skip(leftAloneReason(since));
        }
    }
    if (looksAgainBeforeWrite) {
        // Through the save's writers where it has them (the scratch copy
        // included), so it sees what the save has written so far; else on
        // a connection of its own, closed again (askEngine()).
        const domain::Track &src = source();
        const std::string sourcePath = (src.format == "engine" ? m_enginePath : m_rekordboxPath).toStdString();
        const auto targetNow = cuesNow(ctx, tgt, catalogPath, true);
        const auto sourceNow = cuesNow(ctx, src, sourcePath);
        const bool targetAsRead = targetNow && sameCuesAsReadFor(tgt, *targetNow);
        const std::optional<std::vector<domain::CuePoint>> copied = sourceCuesCopied();
        const bool sourceAsRead =
            sourceNow && (copied ? stillHolds(src, *copied, *sourceNow) : sameCuesAsReadFor(src, *sourceNow));
        if (!targetAsRead || !sourceAsRead) {
            const bool unreadable = !targetNow || !sourceNow;
            const std::string &side = (!targetNow || !targetAsRead) ? targetFormat : src.format;
            noteCuesNotAsRead(ctx, tgt, side, unreadable, "sync");
            return ChangeOutcome::skip();
        }
    }

    // Before anything of the track is recorded or written, in any library:
    // neither side was planned from cues at a guess, and Engine can place
    // the ones it gets (#433).
    if (!m_plan.cuesToApply.empty()) {
        requirePlacedCues(ctx, catalogPath, tgt, tgt.cues);
        requirePlacedCues(ctx, catalogPath, source(), source().cues);
        if (targetFormat == "engine") {
            writer.engine->requireCueRate(tgt.sourceId);
        }
    }

    // A change that moves the DJ's cues records where they were first
    // (#192), just before the writer writes, after every refusal that
    // leaves the track alone: the target's cues as the catalog holds them
    // now and the plan's, both on the target's own timeline (Engine's
    // stored positions, the file's shift taken off the plan's as the
    // writer takes it off). Unrecorded, nothing is written: the track is
    // left alone and the summary says so.
    const auto recordFirst = [&]() -> std::optional<ChangeOutcome> {
        const std::string movedBy = cueOriginsMovedBy();
        if (movedBy.empty()) {
            return std::nullopt;
        }
        try {
            const auto before = cuesNow(ctx, tgt, catalogPath, true);
            if (!before) {
                throw std::runtime_error("the cues on " + targetFormat + " could not be read");
            }
            std::vector<domain::CuePoint> after = m_plan.cuesToApply;
            if (targetFormat == "engine") {
                after = onEngineTimeline(std::move(after), writer.engine->cueTimelineShiftMs(tgt.sourceId));
            }
            recordCueMoves(ctx, catalogPath, tgt, cueOriginsLibraryOf(targetFormat, tgt.analysisFile), *before, after,
                           movedBy);
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            throw;  // the save's own answer for a damaged row (save_loop.cpp)
        } catch (const std::exception &e) {
            const QString title = QString::fromStdString(tgt.title.empty() ? tgt.filename : tgt.title);
            ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: where its cue points were first could not be "
                                              "recorded.").arg(title));
            ctx.log().record("sync: left track id=" + tgt.sourceId + " on " + targetFormat
                             + " alone: its cue origins could not be recorded: " + e.what());
            return ChangeOutcome::skip();
        }
        return std::nullopt;
    };

    if (targetFormat == "rekordbox") {
        const auto *pathIndex = sharedAnlzPathIndex(ctx, path);
        const uint32_t trackId = static_cast<uint32_t>(std::stoul(tgt.sourceId));
        auto analyzePath = pathIndex ? pathIndex->pathFor(trackId)
                                     : infrastructure::rekordbox::findAnlzPathForTrackId(catalogPath, trackId);
        const std::vector<std::string> written = analyzePath
            ? infrastructure::rekordbox::rekordboxCueFilesFor(catalogPath, *analyzePath)
            : std::vector<std::string>{};
        // A pulled stick can leave an analysis file empty or damaged:
        // leave the track alone and name it, before anything is written,
        // backed up or recorded for it. What counts as damaged, and what
        // is left to the writer to fail on, is in
        // leaveAloneDamagedCueFiles().
        if (analyzePath
            && infrastructure::rekordbox::cueFilesState(written)
                == infrastructure::rekordbox::CueFileState::Damaged) {
            return leaveAloneDamagedCueFiles(ctx, tgt);
        }
        // The cues go into the OneLibrary rows of the file naming the
        // analysis files written here, which are one cue list with this
        // row. A row of the file naming files of its own holds cues of its
        // own, which nothing compared with these: whether they belong
        // there too, Sync cannot know, so it writes nothing for the track.
        // Asked before anything is written. A lookup that fails is left to
        // the mirror below, which fails the change over it.
        if (!tgt.filePath.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(catalogPath)) {
            std::vector<std::int64_t> ofTheirOwn;
            try {
                // In every spelling of the path: a row of its own in
                // another spelling is as unknown as one in this.
                sharedOneLibraryWriter(ctx, catalogPath).contentIdsSharingFiles(tgt.filePath, written, &ofTheirOwn);
            } catch (const std::exception &) {
                ofTheirOwn.clear();
            }
            if (!ofTheirOwn.empty()) {
                return leftAloneAsUnknown(ctx, tgt, "OneLibrary lists its file under a row with analysis files of its own");
            }
        }
        if (auto refused = recordFirst()) {
            return *refused;
        }
        for (const auto &file : written) {
            ctx.backupOnce(file, "sync");
        }
        writer.rekordbox->writeHotCues(tgt.sourceId, m_plan.cuesToApply);
        recordCuesLeftOut(ctx, tgt.filePath, tgt.sourceId, m_plan.cuesToApply);
        // export.pdb and exportLibrary.db are the SAME library in two
        // formats, not two catalogs, so a cue written to one and not the
        // other leaves rekordbox 7 showing a track the older export says
        // has cues and this one says does not. Every other cue-writing
        // workflow mirrors here; Sync did not, which is what made a
        // rekordbox sync a two-way sync on a three-format stick.
        //
        // A mirror failure fails the change. It used to be logged while
        // the save reported success -- the argument being that a stale
        // copy you can re-sync beats a failed save -- but nobody re-syncs
        // a library they were told had synced. Failing the change also
        // takes the DeviceLibrary half back out -- the save loop restores
        // every file the change declared -- so the stick is left as it was
        // before this track, not half synced.
        //
        // Through mirrorCuesToSharingRowsOrExplain() rather than a write
        // of its own, because writing blind here was refusing syncs that
        // are perfectly fine (#14). A track Device Library Plus does not
        // list has no copy to keep in step, so there is nothing to
        // disagree -- but contentIdsAt() throws OneLibraryRowMissing for
        // it, the catch below took that for a mirror failure, and the
        // save loop then rolled back the rekordbox cue write that had
        // already succeeded. On the hardware capture in #14, 635 of 1118
        // tracks have no OneLibrary row, so this was not an edge case:
        // syncing any of them failed the whole save and undid itself.
        //
        // mirrorCuesToSharingRowsOrExplain() finds the rows by the
        // analysis files just written and treats "no row" as nothing to
        // do, which is what it is. A write that
        // genuinely fails still fails the change, and the log now
        // separates the two -- "also wrote into OneLibrary" against
        // "does not list this file; nothing to mirror" -- so the line
        // #14 wanted to assert on can actually carry that weight. It writes
        // only the rows sharing the analysis files just written (#155).
        if (!tgt.filePath.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(catalogPath)) {
            // Its table may name the cue otherwise than the analysis file.
            const infrastructure::onelibrary::KeepsTypedNames keepsNames(sharedOneLibraryWriter(ctx, catalogPath));
            const QString failed = mirrorCuesToSharingRowsOrExplain(
                sharedOneLibraryWriter(ctx, catalogPath), tgt.filePath, written, m_plan.cuesToApply, ctx, "sync",
                QStringLiteral("write the cues for \"%1\"").arg(QString::fromStdString(tgt.title)));
            if (!failed.isEmpty()) {
                return ChangeOutcome::failure(failed);
            }
        }
    } else if (targetFormat == "engine") {
        if (auto refused = recordFirst()) {
            return *refused;
        }
        writer.engine->writeHotCues(tgt.sourceId, m_plan.cuesToApply);
    } else {
        // The row planned (its sourceId is its content id) and the rows of
        // its file naming its analysis file. Another row of the file naming
        // other analysis files holds cues of its own: as above, Sync cannot
        // know whether these belong there, and writes nothing. Nor when the
        // rows could not be looked up.
        std::vector<std::int64_t> namingOther;
        std::vector<std::int64_t> rows;
        try {
            rows = writer.oneLibrary->contentIdsWithAnalysisOf(std::stoll(tgt.sourceId), &namingOther);
        } catch (const infrastructure::onelibrary::OneLibraryRowsUnknown &e) {
            return leftAloneAsUnknown(ctx, tgt, e.what(), /*rowsUnread=*/true);
        }
        if (!namingOther.empty()) {
            return leftAloneAsUnknown(ctx, tgt, "OneLibrary lists its file under another row naming other analysis files");
        }
        // As the rekordbox target above: an analysis file of the row that
        // is there but no valid analysis file (a pulled stick can leave a
        // 0-byte .DAT) leaves the track alone instead of failing the whole
        // save with a raw error. A missing .EXT is different here: it is
        // not among the row's cue files at all (cueFilesForContent() lists
        // only files that are there) and does not fail the save; the
        // OneLibrary writer writes only the cue table, as before #275.
        if (infrastructure::rekordbox::cueFilesState(writer.oneLibrary->cueFilesForContent(std::stoll(tgt.sourceId)))
            == infrastructure::rekordbox::CueFileState::Damaged) {
            return leaveAloneDamagedCueFiles(ctx, tgt);
        }
        if (auto refused = recordFirst()) {
            return *refused;
        }
        // As the rekordbox branch above: a pad the sync creates new in the
        // analysis files gets the source's cue name and colour, one rekordbox
        // already has keeps its own (#335). The save shares its OneLibrary
        // writer, so the flag lives only for this write.
        const infrastructure::onelibrary::NamesForNewCues namesNewCues(writer.oneLibrary);
        const infrastructure::onelibrary::KeepsTypedNames keepsNames(*writer.oneLibrary);
        writer.oneLibrary->writeCuesForContents(rows, m_plan.cuesToApply);
        recordCuesLeftOut(ctx, tgt.filePath, tgt.sourceId, m_plan.cuesToApply);
    }
    writer.session.noteItemApplied();
    ctx.log().record(logLine());
    // rekordbox's analysis onto the row whose cues were just written. What
    // it left alone is a skip of its own, said in the summary note; the
    // cues stand either way. A failure fails this change, cues included.
    if (m_rider) {
        const ChangeOutcome analysis = m_rider->apply(ctx);
        if (!analysis.ok) {
            return analysis;
        }
    }
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> SyncPlanChange::rowsByNumber() const
{
    std::vector<NumberedRow> rows;
    if (m_rider) {
        rows = m_rider->rowsByNumber();
    }
    for (const domain::Track *side : {&target(), &source()}) {
        rows.push_back({side->format, (side->format == "engine" ? m_enginePath : m_rekordboxPath).toStdString(),
                        side->sourceId, side->filePath});
    }
    return rows;
}

}  // namespace seabass::gui
