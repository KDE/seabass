// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/staged_track_check.hpp"

#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "application/path_key.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace
{

// The tolerance Sync Cue Points checks a target with (sync_plan_change.cpp).
constexpr double AsStagedWithinMs = 1.0;

std::optional<std::vector<domain::CuePoint>> cuesNow(SaveContext &ctx, const std::string &catalogPath,
                                                     const domain::Track &row)
{
    if (row.format == "engine") {
        // On Engine's own timeline, as stored, from a connection opened
        // for this one read and closed again: no writer of the save is
        // open yet, and one held across the save would keep m.db open
        // while a batch written through its scratch copy is renamed over
        // it, which Windows refuses.
        infrastructure::engine::LibdjinteropEngineCueWriter reader(catalogPath);
        return reader.storedCues(row.sourceId);
    }
    // Read as the page that staged the change read them: the catalog's own
    // reader, from the analysis files as they are now. The save's other
    // reading (cuesOnStickNow()) says nothing where a row names no
    // analysis file or its .DAT is gone, which the page read as no cues or
    // as the .EXT's; compared with that, a track nobody touched would be
    // said to have changed.
    return cuesForRecord(ctx, catalogPath, row);
}

// The analysis file `row` (rekordbox or OneLibrary) names is not on the
// stick now: no .EXT, or one of 0 bytes as a pulled stick leaves. Not where
// it is there but damaged, and not where the row names none.
bool analysisFileGone(const std::string &catalogPath, const domain::Track &row)
{
    namespace rb = infrastructure::rekordbox;
    try {
        std::string analyzePath = row.analysisFile;
        if (analyzePath.empty() && row.format == "rekordbox") {
            analyzePath = rb::findAnlzPathForTrackId(catalogPath, static_cast<std::uint32_t>(std::stoul(row.sourceId)))
                              .value_or(std::string());
        }
        if (analyzePath.empty()) {
            return false;
        }
        bool damaged = false;
        const auto cues =
            rb::readAnalysisFileCues(*rb::anlzSourceForPioneerRoot(catalogPath), analyzePath, nullptr, &damaged);
        return !cues && !damaged;
    } catch (const std::exception &) {
        return false;
    }
}

// `row.cues` on the timeline cuesNow() gives them on: Engine's were read
// onto rekordbox's, by the shift the reader added.
std::vector<domain::CuePoint> asStaged(const domain::Track &row)
{
    std::vector<domain::CuePoint> cues = row.cues;
    if (row.format == "engine") {
        for (domain::CuePoint &cue : cues) {
            cue.positionMs -= row.cueTimelineShiftMs;
            if (cue.isLoop) {
                cue.loopEndMs -= row.cueTimelineShiftMs;
            }
        }
    }
    return cues;
}

// `track` as its row in `track.format` has it. A track folded from more
// than one catalog carries the union of their cues in Track::cues; the
// row's own cues, analysis file and shift are in its CatalogRowRef. A
// track of one row has its own in Track::cues already.
domain::Track ownRow(const domain::Track &track)
{
    domain::Track row = track;
    if (track.catalogRows.size() > 1) {
        for (const domain::CatalogRowRef &ref : track.catalogRows) {
            if (ref.format == track.format && ref.sourceId == track.sourceId) {
                row.cues = ref.cues;
                row.cueTimelineShiftMs = ref.cueTimelineShiftMs;
                if (!ref.analysisFile.empty()) {
                    row.analysisFile = ref.analysisFile;
                }
            }
        }
    }
    return row;
}

// What `track` held in `format` when it was staged: its CatalogRowRef
// there, or the track's own values for a track of one row.
std::optional<domain::TrackAnnotation> stagedAnnotation(const domain::Track &track, const std::string &format)
{
    for (const domain::CatalogRowRef &ref : track.catalogRows) {
        if (ref.format == format) {
            return ref.annotation;
        }
    }
    if (track.format == format) {
        return domain::TrackAnnotation{track.rating, track.comment};
    }
    return std::nullopt;
}

std::string sourceIdIn(const domain::Track &track, const std::string &format)
{
    for (const domain::CatalogRowRef &ref : track.catalogRows) {
        if (ref.format == format) {
            return ref.sourceId;
        }
    }
    return track.format == format ? track.sourceId : std::string();
}

bool sameAs(const domain::TrackAnnotation &staged, const domain::TrackAnnotation &now, AnnotationFields fields)
{
    return (!fields.rating || staged.rating == now.rating) && (!fields.comment || staged.comment == now.comment);
}

// OneLibrary's ratings and comments, read once for the whole save through
// the writer the save writes OneLibrary with (it is the same call the
// change makes when it applies, so opening it here opens nothing the save
// would not), before any change has written.
using OneLibraryAnnotations = std::map<int64_t, domain::TrackAnnotation>;

const OneLibraryAnnotations &oneLibraryAnnotations(SaveContext &ctx, const std::string &pioneerRoot)
{
    return ctx.sharedForWholeSave<OneLibraryAnnotations>(
        "staged-check:onelibrary:" + application::normalizedPathKey(pioneerRoot), [&] {
            auto &writer = sharedOneLibraryWriter(ctx, pioneerRoot, pathToUtf8(pathFromUtf8(pioneerRoot).parent_path()));
            return std::make_unique<OneLibraryAnnotations>(writer.annotations());
        });
}

// export.pdb as the save found it, read once for the whole save. The
// writer only holds the file's bytes; nothing is written through it.
const infrastructure::rekordbox::PdbRowWriter &pdbAsFound(SaveContext &ctx, const std::string &pioneerRoot)
{
    const std::string pdbPath = pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
    return ctx.sharedForWholeSave<infrastructure::rekordbox::PdbRowWriter>(
        "staged-check:pdb:" + application::normalizedPathKey(pdbPath),
        [&] { return std::make_unique<infrastructure::rekordbox::PdbRowWriter>(pdbPath); });
}

SinceStaged oneLibrarySinceStaged(SaveContext &ctx, const std::string &pioneerRoot, const domain::Track &track,
                                  AnnotationFields fields)
{
    const std::optional<domain::TrackAnnotation> staged = stagedAnnotation(track, "onelibrary");
    const std::string id = sourceIdIn(track, "onelibrary");
    if (!staged || id.empty()) {
        // Not listed there when it was staged: the change writes it only
        // where it is listed, and there is nothing it was chosen against.
        return SinceStaged::Same;
    }
    const OneLibraryAnnotations &now = oneLibraryAnnotations(ctx, pioneerRoot);
    const auto it = now.find(std::stoll(id));
    if (it == now.end()) {
        return SinceStaged::Unreadable;
    }
    return sameAs(*staged, it->second, fields) ? SinceStaged::Same : SinceStaged::Changed;
}

}  // namespace

SinceStaged annotationSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                                  AnnotationFields fields)
{
    if (!fields.rating && !fields.comment) {
        return SinceStaged::Same;
    }
    try {
        if (track.format == "engine") {
            const std::optional<domain::TrackAnnotation> staged = stagedAnnotation(track, "engine");
            // A connection of its own, closed again, for the reason
            // cuesNow() gives.
            infrastructure::engine::LibdjinteropEngineCueWriter reader(catalogPath);
            const std::optional<domain::TrackAnnotation> now = reader.storedAnnotation(track.sourceId);
            if (!staged || !now) {
                return SinceStaged::Unreadable;
            }
            return sameAs(*staged, *now, fields) ? SinceStaged::Same : SinceStaged::Changed;
        }
        if (track.format == "rekordbox") {
            if (fields.rating) {
                const std::optional<domain::TrackAnnotation> staged = stagedAnnotation(track, "rekordbox");
                const std::optional<int> byte =
                    pdbAsFound(ctx, catalogPath).trackRating(static_cast<uint32_t>(std::stoul(track.sourceId)));
                if (!staged || !byte) {
                    return SinceStaged::Unreadable;
                }
                // The reader's rule: 0 is no stars.
                const std::optional<int> now = *byte > 0 ? std::optional<int>(*byte) : std::nullopt;
                if (staged->rating != now) {
                    return SinceStaged::Changed;
                }
            }
            if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(catalogPath)) {
                return oneLibrarySinceStaged(ctx, catalogPath, track, fields);
            }
            return SinceStaged::Same;
        }
        if (track.format == "onelibrary") {
            return oneLibrarySinceStaged(ctx, catalogPath, track, fields);
        }
    } catch (const std::exception &) {
        return SinceStaged::Unreadable;
    }
    return SinceStaged::Same;
}

QString annotationFieldsText(AnnotationFields fields)
{
    if (fields.rating && fields.comment) {
        return QStringLiteral("rating and comment");
    }
    return fields.rating ? QStringLiteral("rating") : QStringLiteral("comment");
}

SinceStaged cuesSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track)
{
    const domain::Track row = ownRow(track);
    std::optional<std::vector<domain::CuePoint>> now;
    try {
        now = cuesNow(ctx, catalogPath, row);
    } catch (const infrastructure::engine::DamagedEngineRowError &) {
        // An Engine row whose cue blob is damaged: its writer refuses it
        // before writing anything of it and the save says so, as it always
        // has. Left alone here, it would be said as a track that changed.
        return SinceStaged::Same;
    } catch (const std::exception &) {
        return SinceStaged::Unreadable;
    }
    if (!now) {
        return SinceStaged::Unreadable;
    }
    if (domain::sameCuesAsRead(asStaged(row), *now, AsStagedWithinMs, !row.cueRateUnverified)) {
        return SinceStaged::Same;
    }
    if (row.format != "engine" && now->empty() && analysisFileGone(catalogPath, row)) {
        return SinceStaged::FileGone;
    }
    return SinceStaged::Changed;
}

QString changedSinceStagedNote(const std::string &title, const QString &what)
{
    return QStringLiteral("%1 was left alone: its %2 changed on the stick after you chose this. Look at it again on "
                          "this page and choose anew.")
        .arg(QString::fromStdString(title), what);
}

void noteChangedSinceStaged(SaveContext &ctx, const domain::Track &row, SinceStaged since, const QString &what,
                            const std::string &logTag)
{
    const std::string title = row.title.empty() ? row.filename : row.title;
    ctx.addSummaryNote(changedSinceStagedNote(title, what));
    ctx.log().record(logTag + ": left \"" + title + "\" (" + row.format + ", id=" + row.sourceId + ") alone: its "
                     + what.toStdString()
                     + (since == SinceStaged::Unreadable ? " could not be read again at Save"
                        : since == SinceStaged::FileGone ? "' analysis file is not on the stick any more"
                                                         : " changed on the stick after it was staged"));
}

}  // namespace seabass::gui
