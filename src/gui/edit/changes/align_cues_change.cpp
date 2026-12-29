// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/align_cues_change.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include "application/path_key.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "domain/sync_planning.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *AlignLabel = "align-cues";

// The writers of one save's aligned cues for one format, as
// RemoveJunkCueChange has them for its removals (see its comments for why
// each is opened the way it is: the cue data is in the analysis files and
// export.pdb is never written, Engine goes through the save's shared
// write session, OneLibrary through the save's shared writer).
struct AlignCuesWriterContext
{
    AlignCuesWriterContext(const QString &format, const QString &path, SaveContext &ctx, const std::string &label)
    {
        const std::string root = path.toStdString();
        if (format == "rekordbox") {
            rekordbox = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(root, sharedAnlzPathIndex(ctx, path));
            hasOneLibrary = infrastructure::onelibrary::OneLibraryCueWriter::existsFor(root);
            if (hasOneLibrary) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), label);
            }
        } else if (format == "engine") {
            engineSession = &sharedFormatWriteSession(ctx, "engine", root, 0, label);
            engine = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(engineSession->writeRoot());
            // The scratch copy holds the database, not the audio.
            engine->setAudioRoot(engineSession->realRoot());
            useSaveLeadIns(ctx, *engine, engineSession->realRoot());
        } else {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), label);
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

// A rekordbox catalog's rows, read once a save, whose cues are read again
// from the analysis files when asked, so a check sees what the stick
// holds now (as SyncPlanChange's check of a target reads them).
template <class Reader>
struct RowsNow
{
    explicit RowsNow(const std::string &catalogPath) : reader(makeReader(catalogPath)), rows(reader.readTracks()) {}
    static Reader makeReader(const std::string &catalogPath)
    {
        if constexpr (std::is_same_v<Reader, infrastructure::onelibrary::OneLibraryReader>) {
            return Reader(catalogPath, infrastructure::ReadFor::Writing);
        } else {
            return Reader(catalogPath);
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

// A stored position and the one read may differ by how it is kept (whole
// milliseconds, samples).
constexpr double AsReadWithinMs = 1.0;

// Whether every cue of `now` has the colour and the label the cue read at
// its place had (domain::sameCuesAsRead looks at neither). The list this
// change writes carries them as they were read: a colour or a label set
// since would be put back to the old one, and a rekordbox cue whose colour
// differs from the file's is encoded afresh, without its comment.
bool sameColoursAndLabels(const std::vector<domain::CuePoint> &asRead, const std::vector<domain::CuePoint> &now)
{
    std::vector<bool> taken(now.size(), false);
    for (const domain::CuePoint &read : asRead) {
        bool found = false;
        for (std::size_t i = 0; i < now.size() && !found; ++i) {
            const domain::CuePoint &n = now[i];
            if (taken[i] || n.kind != read.kind || n.hotCueNumber != read.hotCueNumber || n.isLoop != read.isLoop
                || std::abs(n.positionMs - read.positionMs) > AsReadWithinMs) {
                continue;
            }
            if (n.color != read.color || domain::withoutTrailingNuls(n.comment) != domain::withoutTrailingNuls(read.comment)) {
                return false;
            }
            taken[i] = true;
            found = true;
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

}  // namespace

AlignCuesChange::AlignCuesChange(QString path, domain::Track track, std::vector<domain::CuePoint> aligned,
                                 double gridShiftMs, int moved)
    : AlignCuesChange(std::move(path), std::move(track), std::move(aligned), gridShiftMs, moved, AlignLabel,
                      domain::CueOriginLines::StartNew)
{
}

AlignCuesChange::AlignCuesChange(QString path, domain::Track track, std::vector<domain::CuePoint> aligned,
                                 double gridShiftMs, int moved, std::string label, domain::CueOriginLines lines)
    : m_label(std::move(label)), m_lines(lines), m_path(std::move(path)), m_track(std::move(track)),
      m_aligned(std::move(aligned)), m_gridShiftMs(gridShiftMs), m_moved(moved), m_written(moved)
{
}

QString AlignCuesChange::idFor(const domain::Track &track)
{
    return "align-cues:" + junkKeyFor(track);
}

QString AlignCuesChange::id() const
{
    return idFor(m_track);
}

QString AlignCuesChange::owner() const
{
    return QStringLiteral("align-cues");
}

QString AlignCuesChange::description() const
{
    return m_moved == 1 ? QStringLiteral("Move 1 cue point of \"%1\" onto its beat").arg(QString::fromStdString(m_track.title))
                        : QStringLiteral("Move %1 cue points of \"%2\" onto their beats")
                              .arg(m_moved).arg(QString::fromStdString(m_track.title));
}

QString AlignCuesChange::subject() const
{
    return QString::fromStdString(m_track.title);
}

QString AlignCuesChange::unit() const
{
    return QStringLiteral("cue points");
}

int AlignCuesChange::unitsWritten() const
{
    return m_written;
}

QString AlignCuesChange::verb() const
{
    return QStringLiteral("aligned");
}

QStringList AlignCuesChange::formatsTouched() const
{
    return {QString::fromStdString(m_track.format)};
}

std::vector<BackupTarget> AlignCuesChange::filesToBackup(SaveContext &ctx) const
{
    // Cues only: export.pdb is never written (see RekordboxCueWriter).
    const std::string &label = m_label;
    std::vector<BackupTarget> targets;
    for (const auto &file : filesWrittenFor(WriteScope{.catalogRows = false, .oneLibraryMirror = true},
                                            {m_track.format, m_track.sourceId}, m_path, ctx)) {
        targets.push_back({file, label});
    }
    // Where the cues were first (#192), written before they move: a new
    // record goes again on Undo, an older one comes back.
    if (auto origins = cueOriginsBackupTarget(m_path.toStdString(), m_track, label)) {
        targets.push_back(*origins);
    }
    return targets;
}

ChangeOutcome AlignCuesChange::apply(SaveContext &ctx)
{
    const std::string &label = m_label;
    const QString format = QString::fromStdString(m_track.format);
    const std::string root = m_path.toStdString();
    AlignCuesWriterContext &w = ctx.shared<AlignCuesWriterContext>(
        label + ":" + m_track.format, [&]() { return std::make_unique<AlignCuesWriterContext>(format, m_path, ctx, label); });
    m_written = m_moved;

    // The cues the stick holds now, on the timeline `m_aligned` is on, and
    // the ones the page read, on the same: unless they are the same cues,
    // nothing is written. What this change holds is the list as it was
    // read, and it would go over whatever was added or moved since.
    std::optional<std::vector<domain::CuePoint>> now;
    std::vector<domain::CuePoint> asRead = m_track.cues;
    try {
        if (format == "engine") {
            now = w.engine->storedCues(m_track.sourceId);
            for (domain::CuePoint &cue : asRead) {
                cue.positionMs -= m_gridShiftMs;
                if (cue.isLoop) {
                    cue.loopEndMs -= m_gridShiftMs;
                }
            }
        } else if (format == "rekordbox") {
            using Rows = RowsNow<infrastructure::rekordbox::KaitaiRekordboxReader>;
            now = ctx.shared<Rows>(label + ":now:rekordbox", [&]() { return std::make_unique<Rows>(root); })
                      .cuesOf(m_track.sourceId);
        } else if (format == "onelibrary") {
            using Rows = RowsNow<infrastructure::onelibrary::OneLibraryReader>;
            now = ctx.shared<Rows>(label + ":now:onelibrary", [&]() { return std::make_unique<Rows>(root); })
                      .cuesOf(m_track.sourceId);
        } else {
            return ChangeOutcome::failure("Unknown library format: " + format);
        }
    } catch (const std::exception &) {
        now.reset();  // unreadable is not "as read": nothing is written
    }
    if (!now || !domain::sameCuesAsRead(asRead, *now, AsReadWithinMs, true) || !sameColoursAndLabels(asRead, *now)) {
        m_written = 0;
        // A damaged analysis file reads as no cues: not a track that changed.
        const SinceStaged since = whyCuesNotAsRead(ctx, root, m_track, now);
        if (since == SinceStaged::Damaged) {
            noteDamagedCueFiles(ctx, m_track.title.empty() ? m_track.filename : m_track.title, m_track.format,
                                m_track.sourceId, label);
            return ChangeOutcome::skip(leftAloneReason(since));
        }
        const bool changed = since == SinceStaged::Changed;
        const QString title = QString::fromStdString(m_track.title.empty() ? m_track.filename : m_track.title);
        ctx.addSummaryNote(changed ? QStringLiteral("\"%1\" was left alone: its cue points changed after they were read.").arg(title)
                                   : QStringLiteral("\"%1\" was left alone: its cue points could not be read again.").arg(title));
        ctx.log().record(label + ": left \"" + m_track.title + "\" (" + m_track.format + ", id=" + m_track.sourceId
                         + ") alone: " + (changed ? "its cues changed after they were read" : "its cues could not be read again"));
        return ChangeOutcome::skip(leftAloneReason(since));
    }

    // Where each cue was before Seabass first moved it (#192), recorded
    // before a cue moves: the list the stick holds now (checked above to
    // be the one read) and the list written, on the same timeline. A record
    // that cannot be read or written leaves the track alone: its cues are
    // never moved without it.
    try {
        recordCueMoves(ctx, root, m_track, cueOriginsLibraryOf(m_track.format, m_track.analysisFile), *now,
                       m_aligned, label, m_lines);
    } catch (const std::exception &e) {
        m_written = 0;
        const QString title = QString::fromStdString(m_track.title.empty() ? m_track.filename : m_track.title);
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: where its cue points were first could not be "
                                          "recorded.").arg(title));
        ctx.log().record(label + ": left \"" + m_track.title + "\" (" + m_track.format + ", id="
                         + m_track.sourceId + ") alone: its cue origins could not be recorded: " + e.what());
        return ChangeOutcome::skip();
    }

    // Put Back puts a cue's name back with its place and colour: the
    // analysis files take the names for this change only (the writers are
    // the save's, shared with other changes). Align moves a cue and leaves
    // its name to the entry it carries.
    //
    // With names on, the writers write every cue's name of the track, not
    // only those of the cues put back: a cue whose stored name differs
    // from the one read (a malformed comment, say) is rewritten as read,
    // chosen or not. Its place and colour stay as they were.
    const bool namesToo = label != AlignLabel;
    std::vector<std::function<void()>> namesOff;
    const auto withNames = [&](auto &writer) {
        if (namesToo && !writer.writesCueNames()) {
            writer.setWritesCueNames(true);
            namesOff.push_back([&writer]() { writer.setWritesCueNames(false); });
        }
    };
    struct NamesOff
    {
        std::vector<std::function<void()>> &off;
        ~NamesOff()
        {
            for (auto &f : off) {
                f();
            }
        }
    } namesOffAtEnd{namesOff};

    if (format == "rekordbox") {
        const std::vector<infrastructure::rekordbox::MovedCue> moved = infrastructure::rekordbox::movedCues(m_track.cues, m_aligned);
        withNames(*w.rekordbox);
        const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
        const uint32_t trackId = static_cast<uint32_t>(std::stoul(m_track.sourceId));
        const auto analyzePath = pathIndex ? pathIndex->pathFor(trackId)
                                           : infrastructure::rekordbox::findAnlzPathForTrackId(root, trackId);
        if (analyzePath) {
            for (const auto &file : infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath)) {
                ctx.backupOnce(file, label);
            }
        }
        w.rekordbox->writeHotCuesMoved(m_track.sourceId, m_aligned, moved);
        // export.pdb and exportLibrary.db are one library in two formats:
        // a cue moved in one and not the other is a library that disagrees
        // with itself, so a mirror that fails fails the change, and the
        // save puts back what it wrote. A file OneLibrary does not list
        // has no copy to keep in step (as RemoveJunkCueChange).
        //
        // Only into the OneLibrary rows that name the analysis files just
        // written, which are one cue list with this row; their cue tables
        // are kept in step with it. A row of the same file naming files of
        // its own holds cues of its own, which may not be these: the page
        // lists it by itself, measured against its own grid, and it is
        // aligned by its own change. Mirrored from here, DeviceLibrary's
        // list would go over whatever only that row's files hold. An
        // export can list one file under several rows, so this is decided
        // row by row, never for the file. The rows are found by the
        // analysis files, as the page hides them, never by the path: a row
        // naming these files under another spelling of it is hidden all
        // the same, and nothing else would write its cue table.
        if (w.hasOneLibrary && !m_track.filePath.empty()) {
            try {
                auto &oneLibrary = sharedOneLibraryWriter(ctx, root);
                withNames(oneLibrary);
                const std::vector<std::string> written =
                    analyzePath ? infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath) : std::vector<std::string>{};
                mirrorIntoRowsSharingFiles(ctx, oneLibrary, root, m_track.filePath, written, m_aligned, moved, label, label);
            } catch (const std::exception &e) {
                ctx.log().record(label + ": OneLibrary cue mirror failed: " + e.what());
                return ChangeOutcome::failure(
                    QStringLiteral("Could not move the cue points in Device Library Plus: %1. The save stops here "
                                   "and puts back what this change wrote, so DeviceLibrary and Device Library "
                                   "Plus stay in agreement.")
                        .arg(QString::fromUtf8(e.what())));
            }
        }
    } else if (format == "engine") {
        // As Engine stores them: no offset taken off, the row's mark left
        // as it is (a marked row is never listed).
        w.engine->writeEngineStoredCues(m_track.sourceId, m_aligned);
        w.engineSession->noteItemApplied();
    } else {
        // The row the page listed and read, and the rows of the same file
        // naming the very same analysis files, which the page listed as
        // this one (one cue source: their cue tables are kept in step with
        // it). Never a row naming other files, DeviceLibrary's among them.
        withNames(*w.oneLibrary);
        writeOneLibraryRow(*w.oneLibrary, std::stoll(m_track.sourceId), m_aligned,
                           infrastructure::rekordbox::movedCues(m_track.cues, m_aligned));
    }
    ctx.log().record(label + ": moved " + std::to_string(m_moved) + " cue point(s) of \"" + m_track.title
                     + "\" (" + m_track.format + ", id=" + m_track.sourceId + ")"
                     + (label == AlignLabel ? " onto the beat grid" : " back where they were first"));
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> AlignCuesChange::rowsByNumber() const
{
    return numberedRowsOf(m_track, QString::fromStdString(m_track.format), m_path);
}

}  // namespace seabass::gui
