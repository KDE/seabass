// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/add_cue_change.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "application/ports/cue_writer.hpp"
#include "application/path_key.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

QString formatPosition(double positionMs)
{
    int totalSeconds = static_cast<int>(positionMs / 1000.0);
    int minutes = totalSeconds / 60;
    int seconds = totalSeconds % 60;
    return QStringLiteral("%1:%2").arg(minutes).arg(seconds, 2, 10, QLatin1Char('0'));
}

}  // namespace

AddCueChange::AddCueChange(QString format, QString path, QString sourceId, double positionMs, QString kind,
                            int hotCueNumber, QString color, QString comment, bool isLoop, double loopEndMs,
                            QString trackTitle, QString trackFilePath, bool padWasFree)
    : m_format(std::move(format)),
      m_path(std::move(path)),
      m_sourceId(std::move(sourceId)),
      m_positionMs(positionMs),
      m_kind(std::move(kind)),
      m_hotCueNumber(hotCueNumber),
      m_color(std::move(color)),
      m_comment(std::move(comment)),
      m_isLoop(isLoop),
      m_loopEndMs(loopEndMs),
      m_trackTitle(std::move(trackTitle)),
      m_trackFilePath(std::move(trackFilePath)),
      m_padWasFree(padWasFree)
{
}

namespace
{

QString idOf(const QString &format, const QString &path, const QString &sourceId, const QString &slot)
{
    return "addcue:" + format + ":" + sourceId + ":" + slot + ":" + path;
}

QString padSlot(int pad)
{
    return QStringLiteral("hot%1").arg(pad);
}

}  // namespace

QString AddCueChange::idForPad(const QString &format, const QString &path, const QString &sourceId, int pad)
{
    return idOf(format, path, sourceId, padSlot(pad));
}

QString AddCueChange::id() const
{
    // A hot slot can hold one cue: staging the same slot twice replaces
    // the earlier one. Memory cues are distinct per position. The track is
    // its library and its id: each stick numbers its tracks from its own
    // catalog, so the same id and slot on another stick is another cue.
    // The path last, as it may hold a colon of its own.
    return idOf(m_format, m_path, m_sourceId,
                m_kind == "hot" ? padSlot(m_hotCueNumber)
                                : QStringLiteral("memory@%1").arg(static_cast<int>(m_positionMs)));
}

QString AddCueChange::description() const
{
    QString what = m_isLoop ? QStringLiteral("hot loop %1").arg(m_hotCueNumber)
        : m_kind == "hot"  ? QStringLiteral("hot cue %1").arg(m_hotCueNumber)
                           : QStringLiteral("memory cue");
    QString track = m_trackTitle.isEmpty() ? "track " + m_sourceId : "\"" + m_trackTitle + "\"";
    return QStringLiteral("Add %1 at %2 to %3").arg(what, formatPosition(m_positionMs), track);
}

QString AddCueChange::verb() const
{
    return QStringLiteral("added");
}

QString AddCueChange::unit() const
{
    return QStringLiteral("cues");
}

QStringList AddCueChange::formatsTouched() const
{
    return {m_format};
}

QVariantMap AddCueChange::summary() const
{
    return {
        {"changeId", id()},
        {"format", m_format},
        {"path", m_path},
        {"sourceId", m_sourceId},
        {"kind", m_kind},
        {"hotCueNumber", m_hotCueNumber},
        {"positionMs", m_positionMs},
        {"isLoop", m_isLoop},
        {"loopEndMs", m_loopEndMs},
        {"color", m_color},
        {"comment", m_comment},
    };
}

std::vector<BackupTarget> AddCueChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    for (const auto &file :
         filesWrittenFor(WriteScope{.catalogRows = false, .oneLibraryMirror = true}, {m_format.toStdString(), m_sourceId.toStdString()}, m_path, ctx)) {
        targets.push_back({file, "add-cue"});
    }
    return targets;
}

std::vector<RekordboxWrite> AddCueChange::rekordboxWrites() const
{
    if (!m_written) {
        return {};
    }
    return {*m_written};
}

namespace
{

// The name typed for the cue, or that none was, goes into the analysis
// files: on a taken pad the old cue's would stay otherwise (#239). The
// other cues are written with the names just read. On while it lives, as
// the save shares the writer.
class TypedName
{
public:
    explicit TypedName(infrastructure::onelibrary::OneLibraryCueWriter &writer)
        : m_writer(writer), m_was(writer.writesCueNames())
    {
        m_writer.setWritesCueNames(true);
    }
    ~TypedName() { m_writer.setWritesCueNames(m_was); }
    TypedName(const TypedName &) = delete;
    TypedName &operator=(const TypedName &) = delete;

private:
    infrastructure::onelibrary::OneLibraryCueWriter &m_writer;
    bool m_was;
};

}  // namespace

ChangeOutcome AddCueChange::apply(SaveContext &ctx)
{
    m_written.reset();
    m_notedWhyLeftAlone = false;
    // Never trust whatever cue list the calling page had cached --
    // re-scan fresh (via the shared cache, which itself re-reads
    // whenever the catalog's stamp has moved) so the augmented list
    // below always starts from this track's real current state.
    //
    // Engine through the save's write session for m.db: when an earlier
    // change of this save put it behind a scratch copy, that copy is
    // where this save's Engine writes are, and the stick's m.db is still
    // the one from before the save (the cache would hand back that).
    FormatWriteSession *engineSession =
        m_format == "engine" ? &sharedFormatWriteSession(ctx, "engine", m_path.toStdString(), 0, "add-cue") : nullptr;
    std::vector<domain::Track> tracks;
    if (engineSession && engineSession->usesScratch()) {
        infrastructure::engine::LibdjinteropEngineReader reader(engineSession->writeRoot());
        reader.setAudioRoot(engineSession->realRoot());
        // At the rate the writer below puts them back at (#433).
        useSaveRates(ctx, reader, engineSession->realRoot());
        if (auto row = reader.readTrack(m_sourceId.toStdString())) {
            tracks.push_back(std::move(*row));
        }
    } else {
        tracks = LibraryCatalogCache::instance().tracksFor(m_format.toStdString(), m_path.toStdString(), ctx.progress(),
                                                          ctx.cancel());
    }

    std::string id = m_sourceId.toStdString();
    const domain::Track *track = nullptr;
    for (const auto &t : tracks) {
        if (t.sourceId == id) {
            track = &t;
            break;
        }
    }
    if (!track) {
        // Gone since the cue was set (#425): the rest of the save goes on.
        ctx.addSummaryNote(QStringLiteral("%1 was left alone: %2 no longer lists it. Open Browse Library again to see "
                                          "what it holds.")
                               .arg(m_trackTitle.isEmpty() ? QStringLiteral("A track") : m_trackTitle,
                                    formatLabel(m_format.toStdString())));
        ctx.log().record("add-cue: left " + m_format.toStdString() + " track id=" + id
                         + " alone: the library no longer lists it");
        m_notedWhyLeftAlone = true;
        return ChangeOutcome::leaveAlone();
    }
    // Written as the track's whole set, the new cue would replace the ones
    // that could not be read. Engine's writer skips such a row itself.
    if (track->cuesDamaged && m_format != "engine") {
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: its cue points could not be read.")
                               .arg(QString::fromStdString(track->title)));
        ctx.log().record("add-cue: left " + m_format.toStdString() + " track id=" + id + " alone: its cues could not be read");
        return ChangeOutcome::leaveAlone();
    }
    // A damaged analysis file would make the writer throw and fail the
    // whole save: leave this track alone, before anything is recorded or
    // written for it (cueFilesDamaged()). Its files were backed up already,
    // with every change's filesToBackup(), before the first change applied.
    if (cueFilesDamaged(ctx, m_format.toStdString(), m_path, id)) {
        noteDamagedCueFiles(ctx, track->title.empty() ? track->filename : track->title, m_format.toStdString(), id,
                            "add-cue");
        return ChangeOutcome::leaveAlone();
    }

    if (m_padWasFree && m_kind == "hot"
        && std::any_of(track->cues.begin(), track->cues.end(), [&](const domain::CuePoint &c) {
               return c.kind == domain::CuePoint::Kind::Hot && c.hotCueNumber == m_hotCueNumber;
           })) {
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: %2 has a cue point on pad %3 now, which was free when you "
                                          "added this one. Open Browse Library again, look at the track, then choose again.")
                               .arg(QString::fromStdString(track->title.empty() ? track->filename : track->title),
                                    formatLabel(m_format.toStdString()), QString::number(m_hotCueNumber)));
        ctx.log().record("add-cue: left " + m_format.toStdString() + " track id=" + id + " alone: pad "
                         + std::to_string(m_hotCueNumber) + " was free when the cue was added and holds one now");
        m_notedWhyLeftAlone = true;
        return ChangeOutcome::leaveAlone(LeftAloneReason::ChangedSinceStaged);
    }

    domain::CuePoint newCue;
    newCue.kind = m_kind == "hot" ? domain::CuePoint::Kind::Hot : domain::CuePoint::Kind::Memory;
    newCue.hotCueNumber = newCue.kind == domain::CuePoint::Kind::Hot ? m_hotCueNumber : 0;
    newCue.positionMs = m_positionMs;
    newCue.isLoop = m_isLoop;
    newCue.loopEndMs = m_isLoop ? m_loopEndMs : 0.0;
    newCue.color = m_color.toStdString();
    newCue.comment = m_comment.toStdString();

    std::vector<domain::CuePoint> cues = track->cues;
    if (newCue.kind == domain::CuePoint::Kind::Hot) {
        // A hardware hot-cue pad can only ever hold one cue at a time
        // -- replace whatever's already in this slot rather than
        // adding a second entry claiming the same number, which every
        // writer here already assumes can't happen.
        cues.erase(std::remove_if(cues.begin(), cues.end(),
                                  [&](const domain::CuePoint &c) {
                                      return c.kind == domain::CuePoint::Kind::Hot
                                          && c.hotCueNumber == newCue.hotCueNumber;
                                  }),
                   cues.end());
    }
    cues.push_back(newCue);

    std::string pioneerRoot = m_path.toStdString();
    std::string kind = m_kind.toStdString();
    std::string positionText = std::to_string(static_cast<int>(m_positionMs));

    if (m_format == "onelibrary") {
        // OneLibraryCueWriter is deliberately not an
        // application::CueWriter (it keys by file path, not sourceId
        // -- see its class comment), so this is a separate primary
        // write path rather than another branch of the writer
        // dispatch below.
        if (track->filePath.empty()) {
            ctx.addSummaryNote(QStringLiteral("%1 was left alone: OneLibrary does not say which file it is, so the cue "
                                              "cannot be written there. Open Browse Library again to see what it "
                                              "holds.")
                                   .arg(track->title.empty() ? QStringLiteral("A track")
                                                             : QString::fromStdString(track->title)));
            ctx.log().record("add-cue: left onelibrary track id=" + id + " alone: its row names no file");
            m_notedWhyLeftAlone = true;
            return ChangeOutcome::leaveAlone();
        }
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot), "add-cue");
        // The row listed and the rows naming its analysis file, never
        // another row of the file: `cues` is this row's list.
        auto &oneLibrary = sharedOneLibraryWriter(ctx, pioneerRoot);
        const TypedName typedName(oneLibrary);
        writeOneLibraryRow(oneLibrary, std::stoll(id), cues);
        recordCuesLeftOut(ctx, track->filePath, id, cues);
        ctx.log().record("add-cue: added " + kind + " cue at " + positionText + "ms to OneLibrary track id=" + id
                         + " (\"" + track->title + "\")");
        m_written = RekordboxWrite{track->filePath, cues, std::nullopt, std::nullopt, std::nullopt, track->cues};
        // As below for the other formats: the next cue of this save reads
        // the list again, and must not get it from before this write.
        LibraryCatalogCache::instance().invalidateWithOneLibraryMirror(m_format.toStdString(),
                                                                       m_path.toStdString());
        return ChangeOutcome::success();
    }

    application::CueWriter *writer = nullptr;
    std::unique_ptr<application::CueWriter> ownedWriter;
    if (m_format == "rekordbox") {
        const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
        auto rekordboxWriter = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(pioneerRoot, pathIndex);
        rekordboxWriter->setWritesCueNames(true);  // see TypedName
        ownedWriter = std::move(rekordboxWriter);
        writer = ownedWriter.get();
        auto analyzePath = pathIndex
            ? pathIndex->pathFor(static_cast<uint32_t>(std::stoul(id)))
            : infrastructure::rekordbox::findAnlzPathForTrackId(pioneerRoot, static_cast<uint32_t>(std::stoul(id)));
        if (analyzePath) {
            for (const auto &file : infrastructure::rekordbox::rekordboxCueFilesFor(pioneerRoot, *analyzePath)) {
                ctx.backupOnce(file, "add-cue");
            }
        }
    } else {
        // Shared for the save: opening an Engine library is a full SQLite
        // open plus schema detection, and a save adding several cues to
        // the same library should pay that once. On the write session's
        // root, never straight at the stick's m.db: a write there while
        // another change of the save holds a scratch copy is overwritten
        // when the copy is committed (RemoveJunkCueChange's fix, for the
        // same bug). Hint 0: a cue never asks for a scratch copy itself.
        // The session took the database's backup.
        const std::string root = engineSession->writeRoot();
        writer = &ctx.shared<infrastructure::engine::LibdjinteropEngineCueWriter>(
            "add-cue:engine-writer:" + application::normalizedPathKey(root), [&]() {
                auto made = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(root);
                // The scratch copy holds the database, not the audio.
                made->setAudioRoot(engineSession->realRoot());
                useSaveLeadIns(ctx, *made, engineSession->realRoot());
                return made;
            });
    }

    writer->writeHotCues(id, cues);
    if (m_format == "rekordbox") {
        recordCuesLeftOut(ctx, track->filePath, id, cues);
    }
    if (engineSession) {
        // Counted, because a session discards a scratch copy nothing was
        // applied to, and this cue with it.
        engineSession->noteItemApplied();
    }
    // Right away, not after the save: the next AddCueChange in this save
    // re-reads the track through the cache, and the cache's freshness
    // key, the catalog's stamp, can miss a write: FAT32 keeps times in
    // 2-second steps, and a rewrite of the same size within one keeps
    // them. A second cue added within those two seconds read the list
    // from before the first write and wrote it back without that cue.
    LibraryCatalogCache::instance().invalidateWithOneLibraryMirror(m_format.toStdString(), m_path.toStdString());
    ctx.log().record("add-cue: added " + kind + (m_isLoop ? " loop" : " cue") + " at " + positionText + "ms to track id="
                     + id + " (\"" + track->title + "\")");

    // The OneLibrary mirror. export.pdb and exportLibrary.db are one
    // library in two formats, so a cue that reached one and not the other
    // is a library that disagrees with itself.
    //
    // A failure here fails the change. It used to be logged and the save
    // reported success, which told the user their cue was written when a
    // player reading Device Library Plus would not show it. Failing the
    // change also takes the DeviceLibrary half back out: the save loop
    // restores every file this change declared (runSaveLoop and
    // SaveContext::rollBackChange), so the two formats stay in agreement
    // rather than half the library holding a cue the other half lacks.
    //
    // A file OneLibrary does not list at all is not a disagreement: there
    // is no Device Library Plus copy of the track to keep in step, and a
    // player reading only that database does not show the track either.
    // Refusing it made Add Cue impossible for every such track -- 635 of
    // 1118 on a real stick.
    if (m_format == "rekordbox" && !track->filePath.empty()
        && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot)) {
        try {
            auto &oneLibrary = sharedOneLibraryWriter(ctx, pioneerRoot);
            const TypedName typedName(oneLibrary);
            if (!mirrorIntoRowsSharingFiles(ctx, oneLibrary, pioneerRoot, track->filePath,
                                            deviceLibraryCueFiles(ctx, m_path, id), cues, {}, "add-cue", "add-cue")
                     .empty()) {
                // Only the rows naming the analysis files just written: a
                // row with files of its own holds cues of its own.
                recordCuesLeftOut(ctx, track->filePath, id, cues);
                ctx.log().record("add-cue: also wrote into OneLibrary");
            }
        } catch (const std::exception &e) {
            ctx.log().record(std::string("add-cue: OneLibrary write failed: ") + e.what());
            return ChangeOutcome::failure(
                QStringLiteral("Could not write the cue into Device Library Plus: %1. The save stops here and "
                               "puts back what this change wrote, so DeviceLibrary and Device Library Plus stay "
                               "in agreement.")
                    .arg(QString::fromUtf8(e.what())));
        }
    }

    if (m_format == "rekordbox" && !track->filePath.empty()) {
        m_written = RekordboxWrite{track->filePath, cues, std::nullopt, std::nullopt, std::nullopt, track->cues};
    }

    if (m_format == "engine" && newCue.kind == domain::CuePoint::Kind::Memory) {
        int otherMemoryCues = static_cast<int>(
            std::count_if(track->cues.begin(), track->cues.end(),
                          [](const domain::CuePoint &c) { return c.kind == domain::CuePoint::Kind::Memory; }));
        if (otherMemoryCues > 0) {
            ctx.log().record("add-cue: note: Engine keeps only one memory cue (the earliest by position); "
                             "this one may not be kept if an existing memory cue on this track is earlier");
        }
    }
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> AddCueChange::rowsByNumber() const
{
    return {{m_format.toStdString(), m_path.toStdString(), m_sourceId.toStdString(), m_trackFilePath.toStdString()}};
}

}  // namespace seabass::gui
