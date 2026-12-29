// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/copy_cues_change.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include "application/ports/cue_writer.hpp"
#include "domain/duplicate_cue_shift.hpp"
#include "domain/junk_cue.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/format_write_session.hpp"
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

// One format's cue writer plus the rule for which files a given track's
// write needs backed up first. rekordbox names a different file per
// track (its analysis file); the database formats name one file for all.
// Writers only. Which files a write touches is answered by
// filesWrittenFor() in change_helpers -- one definition, so a change cannot
// back up one file while overwriting another.
struct DuplicatesFormatContext
{
    std::unique_ptr<application::CueWriter> writer;
    // rekordbox only: the Device Library Plus half of the same library,
    // written with every copy as Merge Cues and Add Cue do, so the two
    // Pioneer formats never disagree after a save. Owned by the save
    // (SaveContext::shared), not by this context.
    infrastructure::onelibrary::OneLibraryCueWriter *mirror = nullptr;
    // engine only: the save's session for m.db, told of every write.
    FormatWriteSession *engineSession = nullptr;
};

// oneLibrarySourceIdToPath is only consulted when format == "onelibrary"
// -- built by the caller from the actual tracks about to be written
// (OneLibraryCueWriterAdapter's own comment explains why sourceId alone
// isn't enough for this format).
std::unique_ptr<DuplicatesFormatContext> makeContext(
    SaveContext &saveCtx, const QString &format, const QString &path,
    const std::unordered_map<std::string, std::string> &oneLibrarySourceIdToPath)
{
    auto ctx = std::make_unique<DuplicatesFormatContext>();
    if (format == "rekordbox") {
        std::string pioneerRoot = path.toStdString();
        auto writer = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(pioneerRoot);
        writer->setNamesNewCues(true);
        ctx->writer = std::move(writer);
        // A database that is there and will not open throws, and the save
        // puts this change back; a stick without one has nothing to
        // disagree with. See mirrorCuesToSharingRowsOrExplain().
        if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot)) {
            saveCtx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot),
                               "duplicate-cue-consolidation");
            ctx->mirror = &sharedOneLibraryWriter(saveCtx, pioneerRoot);
        }
    } else if (format == "onelibrary") {
        std::string pioneerRoot = path.toStdString();  // same PIONEER root rekordbox uses, see scan()'s own comment
        auto adapter = std::make_unique<OneLibraryCueWriterAdapter>(pioneerRoot, oneLibrarySourceIdToPath);
        // Through the save's writer, like every other OneLibrary write in a
        // save: the adapter's private fallback is never checkpointed.
        adapter->useSharedWriter(sharedOneLibraryWriter(saveCtx, pioneerRoot));
        adapter->setNamesNewCues(true);
        ctx->writer = std::move(adapter);
    } else {
        // Through the save's shared session for this database, never
        // straight at the stick's m.db: another change in the save may
        // have put it behind a scratch copy, and a write made to the real
        // file then is overwritten when the copy is committed back. Hint
        // 0, as in MergeCuesChange: a cue copy never asks for a scratch
        // copy, it only has to land wherever the database is.
        ctx->engineSession =
            &sharedFormatWriteSession(saveCtx, "engine", path.toStdString(), 0, "duplicate-cue-consolidation");
        auto writer =
            std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(ctx->engineSession->writeRoot());
        // The scratch copy holds the database, not the audio: the MP3
        // lead-in that moves a cue onto Engine's timeline is read from the
        // real library (#50).
        writer->setAudioRoot(ctx->engineSession->realRoot());
        useSaveLeadIns(saveCtx, *writer, ctx->engineSession->realRoot());
        ctx->writer = std::move(writer);
    }
    return ctx;
}

}  // namespace

CopyCuesChange::CopyCuesChange(QString format, QString path, QString groupKey, DuplicatesCopyOp op)
    : m_format(std::move(format)), m_path(std::move(path)), m_groupKey(std::move(groupKey)), m_op(std::move(op))
{
    // Worked out once, here, so what the row says before Save and what
    // the save writes cannot differ. Only a copy's cues in the first second
    // are read again by the save (#264): the count of those replaced is the
    // scan's, and a save that replaces another number says so.
    for (size_t i = 0; i < m_op.targets.size(); ++i) {
        const double shift = i < m_op.targetShiftMs.size() ? m_op.targetShiftMs[i] : 0.0;
        domain::MovedCues moved = domain::movedCues(m_op.source.cues, shift, m_op.targets[i].durationSeconds);
        m_cuesLeftOut += moved.leftOut;
        m_anyMoved = m_anyMoved || std::abs(shift) >= domain::NegligibleCueShiftMs;
        // The copy's own cues in the first second stay where they are. One
        // that gets no cue is not written (apply()).
        int replaced = 0;
        if (!moved.cues.empty() || m_op.source.cues.empty()) {
            (void)domain::writtenOverStartCues(m_op.targets[i].cues, moved.cues, m_format == "engine", &replaced,
                                               m_op.targets[i].engineCueWriteShiftMs);
            m_startCuesReplaced += replaced;
        }
        m_startCuesReplacedOf.push_back(replaced);
        m_leftOutOf.push_back(moved.leftOut);
        m_targetCues.push_back(std::move(moved.cues));
    }
}

QString CopyCuesChange::id() const
{
    return "dup:" + m_format + ":" + m_groupKey;
}

QString CopyCuesChange::description() const
{
    QString from = QString::fromStdString(m_op.source.filename.empty() ? m_op.source.sourceId : m_op.source.filename);
    QString title = QString::fromStdString(m_op.source.title);
    QString text = QStringLiteral("Copy %1 cue(s) from %2 onto %3 other copy/copies of \"%4\"")
                       .arg(m_op.source.cues.size())
                       .arg(from)
                       .arg(m_op.targets.size())
                       .arg(title);
    if (m_anyMoved) {
        text += QStringLiteral(", moved to match each copy's timing");
    }
    if (m_cuesLeftOut > 0) {
        text += QStringLiteral("; %1 cue(s) left out, as they would land outside a copy").arg(m_cuesLeftOut);
    }
    if (m_startCuesReplaced > 0) {
        text += QStringLiteral("; %1 cue(s) in a copy's first second are replaced").arg(m_startCuesReplaced);
    }
    return text;
}

QString CopyCuesChange::verb() const
{
    return QStringLiteral("copied");
}

QString CopyCuesChange::unit() const
{
    return QStringLiteral("groups");
}

QStringList CopyCuesChange::formatsTouched() const
{
    return {m_format};
}

// Every target this copy writes to. The source is only read, so it is
// deliberately absent -- naming it would put an unchanged file in the
// backup record for Undo to restore over.
std::vector<BackupTarget> CopyCuesChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    for (const auto &target : m_op.targets) {
        for (const auto &file :
             filesWrittenFor(WriteScope{.oneLibraryMirror = true}, {m_format.toStdString(), target.sourceId}, m_path, ctx)) {
            targets.push_back({file, "duplicate-cue-consolidation"});
        }
        // Where its cues were first (#192), written before they move.
        domain::Track row = target;
        row.format = m_format.toStdString();
        if (auto origins = cueOriginsBackupTarget(m_path.toStdString(), row, "duplicate-cue-consolidation")) {
            targets.push_back(*origins);
        }
    }
    return targets;
}

void CopyCuesChange::beforeSave(SaveContext &ctx)
{
    m_changedSinceStaged.clear();
    const auto check = [&](domain::Track row) {
        row.format = m_format.toStdString();
        if (const SinceStaged since = cuesSinceStaged(ctx, m_path.toStdString(), row); since != SinceStaged::Same) {
            m_changedSinceStaged.emplace_back(std::move(row), since);
        }
    };
    check(m_op.source);
    for (size_t i = 0; i < m_op.targets.size(); ++i) {
        if (m_targetCues[i].empty() && !m_op.source.cues.empty()) {
            continue;  // not written in apply() either
        }
        check(m_op.targets[i]);
    }
}

ChangeOutcome CopyCuesChange::apply(SaveContext &ctx)
{
    // A track of the group changed on the stick since it was chosen
    // (#424): the copy would write over what changed, or copy cues the
    // source no longer has. The whole group is left alone, as for a
    // damaged file below, and each such track is named.
    if (!m_changedSinceStaged.empty()) {
        for (const auto &[row, since] : m_changedSinceStaged) {
            noteChangedSinceStaged(ctx, row, since, QStringLiteral("cues"), "copy-cues",
                                   QStringLiteral("The other copies in its group kept their cue points too."));
        }
        const bool allRead = std::all_of(m_changedSinceStaged.begin(), m_changedSinceStaged.end(),
                                         [](const auto &changed) { return changed.second == SinceStaged::Changed; });
        return ChangeOutcome::leaveAlone(allRead ? LeftAloneReason::ChangedSinceStaged : LeftAloneReason::Other);
    }
    std::string key = "dup:" + m_format.toStdString();
    std::unordered_map<std::string, std::string> oneLibrarySourceIdToPath;
    if (m_format == "onelibrary") {
        oneLibrarySourceIdToPath[m_op.source.sourceId] = m_op.source.filePath;
        for (const auto &target : m_op.targets) {
            oneLibrarySourceIdToPath[target.sourceId] = target.filePath;
        }
        key += ":" + m_groupKey.toStdString();  // the adapter is bound to this group's tracks
    }
    DuplicatesFormatContext &format = ctx.shared<DuplicatesFormatContext>(
        key, [&]() { return makeContext(ctx, m_format, m_path, oneLibrarySourceIdToPath); });

    // Where each copy's cues were first (#192), recorded for every copy
    // before the first is written: all of the group's lines or none. A
    // copy that gets no cue (below) is not written, and not recorded. A
    // record that cannot be written leaves the whole group alone.
    auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(format.writer.get());
    // A copy whose analysis file is damaged would make the writer throw
    // and fail the whole save (cueFilesDamaged()). The whole group is then
    // left alone, before anything is recorded or written for it, as Clean
    // Up leaves its group: written in part, the group would count as
    // copied in the summary while a copy kept its old cues. Once the file
    // is repaired, the next scan offers the group again.
    bool anyDamaged = false;
    for (size_t i = 0; i < m_op.targets.size(); ++i) {
        if (m_targetCues[i].empty() && !m_op.source.cues.empty()) {
            continue;  // not written below either
        }
        const auto &target = m_op.targets[i];
        if (cueFilesDamaged(ctx, m_format.toStdString(), m_path, target.sourceId)) {
            anyDamaged = true;
            noteDamagedCueFiles(ctx, target.title.empty() ? target.filename : target.title, m_format.toStdString(),
                                target.sourceId, "copy-cues",
                                QStringLiteral("The other copies in its group kept their cue points too."));
        }
    }
    if (anyDamaged) {
        return ChangeOutcome::leaveAlone();
    }
    // recordCueWrite() asks this too, and would name the target (#433).
    requirePlacedCues(ctx, m_path.toStdString(), m_op.source, m_op.source.cues);
    std::vector<std::vector<domain::CuePoint>> cuesToWrite(m_op.targets.size());  // by target
    std::vector<int> startCuesReplaced(m_op.targets.size(), 0);
    for (size_t i = 0; i < m_op.targets.size(); ++i) {
        if (m_targetCues[i].empty() && !m_op.source.cues.empty()) {
            continue;
        }
        domain::Track row = m_op.targets[i];
        row.format = m_format.toStdString();
        try {
            const std::vector<domain::CuePoint> now =
                cuesOnStickNow(ctx, m_path.toStdString(), row, engine).value_or(row.cues);
            cuesToWrite[i] = domain::writtenOverStartCues(now, m_targetCues[i], engine != nullptr, nullptr,
                                                          row.engineCueWriteShiftMs);
            (void)domain::writtenOverStartCues(cuesBeforeSave(ctx, row, now), m_targetCues[i], engine != nullptr,
                                               &startCuesReplaced[i], row.engineCueWriteShiftMs);
            recordCueWrite(ctx, m_path.toStdString(), row, cuesToWrite[i], "copy-cues", engine);
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            throw;  // the save's own answer for a damaged row (save_loop.cpp)
        } catch (const std::exception &e) {
            sayOriginsNotRecorded(ctx, "duplicate-cue-consolidation", row, e);
            return ChangeOutcome::skip();
        }
    }

    for (size_t i = 0; i < m_op.targets.size(); ++i) {
        const auto &target = m_op.targets[i];
        const std::vector<domain::CuePoint> &cues = cuesToWrite[i];
        const double shift = i < m_op.targetShiftMs.size() ? m_op.targetShiftMs[i] : 0.0;
        const int leftOut = m_leftOutOf[i];
        if (m_targetCues[i].empty() && !m_op.source.cues.empty()) {
            // Every cue would land off this copy's ends. Writing the empty
            // set would only take away whatever the copy has.
            ctx.log().record("copied no cue to track id=" + target.sourceId + ": all "
                             + std::to_string(leftOut) + " from track id=" + m_op.source.sourceId
                             + " would land outside it once moved by " + std::to_string(shift) + " ms");
            continue;
        }
        for (const auto &file :
             filesWrittenFor(WriteScope{.oneLibraryMirror = true}, {m_format.toStdString(), target.sourceId}, m_path, ctx)) {
            ctx.backupOnce(file, "duplicate-cue-consolidation");
        }
        format.writer->writeHotCues(target.sourceId, cues);
        noteStartCuesReplaced(ctx, target.title.empty() ? target.filename : target.title, m_format.toStdString(),
                              target.sourceId, "copy-cues", m_startCuesReplacedOf[i], startCuesReplaced[i]);
        if (m_format != "engine") {
            recordCuesLeftOut(ctx, target.filePath, target.sourceId, cues);
        }
        if (format.engineSession) {
            format.engineSession->noteItemApplied();
        }
        std::string line = "copied " + std::to_string(cues.size()) + " cue(s) from track id=" + m_op.source.sourceId
            + " to track id=" + target.sourceId;
        if (std::abs(shift) >= domain::NegligibleCueShiftMs) {
            line += ", moved by " + std::to_string(shift) + " ms to line up with it";
        }
        if (leftOut > 0) {
            line += ", " + std::to_string(leftOut) + " left out (outside the track once moved)";
        }
        ctx.log().record(line);
        if (format.mirror && !target.filePath.empty()) {
            const infrastructure::onelibrary::NamesForNewCues names(format.mirror);
            const QString failed = mirrorCuesToSharingRowsOrExplain(
                *format.mirror, target.filePath, deviceLibraryCueFiles(ctx, m_path, target.sourceId), cues, ctx,
                "duplicate-cue-consolidation", QStringLiteral("copy the cues"));
            if (!failed.isEmpty()) {
                return ChangeOutcome::failure(failed);
            }
        }
    }
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> CopyCuesChange::rowsByNumber() const
{
    std::vector<NumberedRow> rows = numberedRowsOf(m_op.source, m_format, m_path);
    for (const domain::Track &target : m_op.targets) {
        const auto more = numberedRowsOf(target, m_format, m_path);
        rows.insert(rows.end(), more.begin(), more.end());
    }
    return rows;
}

}  // namespace seabass::gui
