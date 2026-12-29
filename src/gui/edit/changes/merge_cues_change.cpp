// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/merge_cues_change.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "application/ports/cue_writer.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/onelibrary_cue_writer_adapter.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// The writer of one save's merges for one format: the format's cue
// writer plus, for rekordbox, the best-effort OneLibrary mirror. Created
// by the first MergeCuesChange that needs it, shared by the rest
// (SaveContext::shared); the shared database is backed up once here.
// OneLibrary's adapter is bound to the track it writes, so that format
// gets one context per change.
struct LocalCueWriterContext
{
    LocalCueWriterContext(const QString &format, const QString &path, SaveContext &ctx,
                          std::unordered_map<std::string, std::string> oneLibraryPaths)
    {
        std::string root = path.toStdString();
        if (format == "rekordbox") {
            writer = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(
                root, sharedAnlzPathIndex(ctx, path));
            // The other half of the same library, not an optional extra
            // -- see mirrorCuesToSharingRowsOrExplain() in change_helpers.
            //
            // A database that is THERE and will not open used to be
            // logged here and left as a null mirror, so the write below
            // was skipped and the change reported success having written
            // only half the library. It is allowed to throw now: the save
            // loop turns that into a failed change and puts back what it
            // had written. Absent is still absent -- existsFor() decides
            // that, and a stick with no Device Library Plus has nothing
            // to disagree with.
            if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(root)) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), "local-restore");
                // The save's shared writer: see sharedOneLibraryWriter.
                // A second instance against one database trips the
                // staleness guard and never gets checkpointed.
                mirror = &sharedOneLibraryWriter(ctx, root);
            }
        } else if (format == "engine") {
            // Through the save's shared session for this database, never
            // straight at the stick's m.db. Clean Up, Sync and the repairs
            // put m.db behind a scratch copy for a large enough save, and a
            // write made directly to the real file while that copy exists
            // is overwritten the moment the copy is committed back: the
            // merge is reported as applied and is gone. Hint 0, so a cue
            // restore is never the change that asks for a scratch copy --
            // it only has to land wherever the database currently is. The
            // session takes the backup this used to take itself. Same fix,
            // for the same bug, as RemoveJunkCueChange.
            engineSession = &sharedFormatWriteSession(ctx, "engine", root, 0, "local-restore");
            auto engineWriter = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(engineSession->writeRoot());
            // The scratch copy holds the database, not the audio.
            engineWriter->setAudioRoot(engineSession->realRoot());
            useSaveLeadIns(ctx, *engineWriter, engineSession->realRoot());
            writer = std::move(engineWriter);
        } else {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), "local-restore");
            auto adapter = std::make_unique<OneLibraryCueWriterAdapter>(root, std::move(oneLibraryPaths));
            // The save's shared writer, which backs up each analysis file
            // before its cues are written there (#59); a writer of the
            // adapter's own would write them with no backup behind them.
            adapter->useSharedWriter(sharedOneLibraryWriter(ctx, root));
            writer = std::move(adapter);
        }
    }

    std::unique_ptr<application::CueWriter> writer;
    // Owned by the save (SaveContext::shared), not by this context.
    infrastructure::onelibrary::OneLibraryCueWriter *mirror = nullptr;
    // Engine only: the session that decides where m.db is written this save.
    FormatWriteSession *engineSession = nullptr;
};

}  // namespace

MergeCuesChange::MergeCuesChange(QString format, QString path, domain::RestoreCandidate candidate)
    : m_format(std::move(format)), m_path(std::move(path)), m_candidate(std::move(candidate))
{
}

QString MergeCuesChange::id() const
{
    return "localcue:" + m_format + ":" + QString::fromStdString(m_candidate.stickTrack.sourceId);
}

QString MergeCuesChange::description() const
{
    int added = static_cast<int>(m_candidate.mergedCues.size() - m_candidate.stickTrack.cues.size());
    return QStringLiteral("Merge %1 new cue(s) from the local backup onto \"%2\"")
        .arg(added)
        .arg(QString::fromStdString(m_candidate.stickTrack.title));
}

QString MergeCuesChange::verb() const
{
    return QStringLiteral("merged");
}

QString MergeCuesChange::unit() const
{
    return QStringLiteral("tracks");
}

QStringList MergeCuesChange::formatsTouched() const
{
    return {m_format};
}

// Same shape as RemoveJunkCueChange: the format decides which catalog is
// written, and rekordbox additionally writes this track's own analysis
// file, whose path needs the shared index apply() would use anyway.
std::vector<BackupTarget> MergeCuesChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    const domain::TrackId track{m_format.toStdString(), m_candidate.stickTrack.sourceId};
    for (const auto &file : filesWrittenFor(WriteScope{.catalogRows = false, .oneLibraryMirror = true}, track, m_path, ctx)) {
        targets.push_back({file, "local-restore"});
    }
    domain::Track row = m_candidate.stickTrack;
    row.format = m_format.toStdString();
    if (auto origins = cueOriginsBackupTarget(m_path.toStdString(), row, "local-restore")) {
        targets.push_back(*origins);
    }
    return targets;
}

ChangeOutcome MergeCuesChange::apply(SaveContext &ctx)
{
    const domain::Track &track = m_candidate.stickTrack;
    std::string key = "localcue:" + m_format.toStdString();
    std::unordered_map<std::string, std::string> oneLibraryPaths;
    if (m_format == "onelibrary") {
        oneLibraryPaths[track.sourceId] = track.filePath;
        key += ":" + track.sourceId;
    }
    LocalCueWriterContext &writer = ctx.shared<LocalCueWriterContext>(
        key, [&]() { return std::make_unique<LocalCueWriterContext>(m_format, m_path, ctx, oneLibraryPaths); });

    // A damaged analysis file would make the writer throw and fail the
    // whole save: leave this track alone, before anything is recorded or
    // written for it (cueFilesDamaged()). Its files were backed up already,
    // with every change's filesToBackup(), and so may be the OneLibrary
    // database by the shared writer above.
    if (cueFilesDamaged(ctx, m_format.toStdString(), m_path, track.sourceId)) {
        noteDamagedCueFiles(ctx, track.title.empty() ? track.filename : track.title, m_format.toStdString(),
                            track.sourceId, "merge-cues");
        return ChangeOutcome::leaveAlone();
    }

    if (m_format == "rekordbox") {
        // rekordbox stores cues per track (ANLZ files): back up this
        // track's own file, same as Sync's rekordbox path.
        std::string root = m_path.toStdString();
        const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
        const uint32_t trackId = static_cast<uint32_t>(std::stoul(track.sourceId));
        auto analyzePath = pathIndex ? pathIndex->pathFor(trackId)
                                     : infrastructure::rekordbox::findAnlzPathForTrackId(root, trackId);
        if (analyzePath) {
            for (const auto &file : infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath)) {
                ctx.backupOnce(file, "local-restore");
            }
        }
    }

    // Where the track's cues were first (#192), just before they are
    // written. A record that cannot be written leaves the track alone.
    domain::Track row = track;
    row.format = m_format.toStdString();
    try {
        recordCueWrite(ctx, m_path.toStdString(), row, m_candidate.mergedCues, "merge-cues",
                       dynamic_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(writer.writer.get()));
    } catch (const infrastructure::engine::DamagedEngineRowError &) {
        throw;  // the save's own answer for a damaged row (save_loop.cpp)
    } catch (const std::exception &e) {
        sayOriginsNotRecorded(ctx, "local-restore", row, e);
        return ChangeOutcome::skip();
    }

    // mergedCues is the *complete* cue list to end up with -- the
    // stick's own cues, untouched, plus whichever of the backup's cues
    // filled a gap. writeHotCues() replaces the whole set, so passing
    // anything less would silently drop what's already there.
    writer.writer->writeHotCues(track.sourceId, m_candidate.mergedCues);
    if (writer.engineSession) {
        // Counted, because FormatWriteSession discards a scratch copy
        // nothing was applied to -- and this merge with it.
        writer.engineSession->noteItemApplied();
    }
    int added = static_cast<int>(m_candidate.mergedCues.size() - track.cues.size());
    ctx.log().record("local-restore: merged " + std::to_string(added) + " new cue(s) onto track id=" + track.sourceId
                     + " (\"" + track.title + "\") from local backup");

    if (writer.mirror && !track.filePath.empty()) {
        const QString failed = mirrorCuesToSharingRowsOrExplain(
            *writer.mirror, track.filePath, deviceLibraryCueFiles(ctx, m_path, track.sourceId), m_candidate.mergedCues,
            ctx, "local-restore", QStringLiteral("merge the cues"));
        if (!failed.isEmpty()) {
            return ChangeOutcome::failure(failed);
        }
    }
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> MergeCuesChange::rowsByNumber() const
{
    return {{m_format.toStdString(), m_path.toStdString(), m_candidate.stickTrack.sourceId, m_candidate.stickTrack.filePath}};
}

}  // namespace seabass::gui
