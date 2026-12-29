// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/staged_track_check.hpp"

#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <vector>

#include "application/path_key.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/stick_layout.hpp"

namespace seabass::gui
{

namespace
{

// The tolerance Sync Cue Points checks a target with (sync_plan_change.cpp).
constexpr double AsStagedWithinMs = 1.0;

// One Engine reader per library for every check of the save: opening m.db
// for each track cost the save as much as the reading. Closed again by
// closeStagedTrackReaders() before the first change writes: one held
// across the save would keep m.db open while a batch written through its
// scratch copy is renamed over it, which Windows refuses.
const std::string EngineReadersKey = "staged-check:engine-readers";

struct EngineReaders
{
    std::map<std::string, std::unique_ptr<infrastructure::engine::LibdjinteropEngineCueWriter>> byPath;
};

infrastructure::engine::LibdjinteropEngineCueWriter &engineReader(SaveContext &ctx, const std::string &catalogPath)
{
    auto &readers =
        ctx.sharedForWholeSave<EngineReaders>(EngineReadersKey, [] { return std::make_unique<EngineReaders>(); });
    auto &reader = readers.byPath[application::normalizedPathKey(catalogPath)];
    if (!reader) {
        reader = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(catalogPath);
    }
    return *reader;
}

std::optional<std::vector<domain::CuePoint>> cuesNow(SaveContext &ctx, const std::string &catalogPath,
                                                     const domain::Track &row)
{
    if (row.format == "engine") {
        // On Engine's own timeline, as stored; no writer of the save is
        // open yet.
        return engineReader(ctx, catalogPath).storedCues(row.sourceId);
    }
    // Read as the page that staged the change read them: the catalog's own
    // reader, from the analysis files as they are now. The save's other
    // reading (cuesOnStickNow()) says nothing where a row names no
    // analysis file or its .DAT is gone, which the page read as no cues or
    // as the .EXT's; compared with that, a track nobody touched would be
    // said to have changed.
    return cuesForRecord(ctx, catalogPath, row);
}

// The analysis file `row` (rekordbox or OneLibrary) names, as the stick
// holds it now. The catalog's reader gives no cues for a file that is gone
// and none for one that does not read, alike; this tells the two apart.
enum class AnalysisFileNow {
    // Read whole, or the row names no file.
    Fine,
    // No .EXT, or one of 0 bytes as a pulled stick leaves.
    Gone,
    // There, but its cues do not read, or not all of them.
    Damaged,
};

AnalysisFileNow analysisFileNow(const std::string &catalogPath, const domain::Track &row)
{
    namespace rb = infrastructure::rekordbox;
    std::string analyzePath;
    try {
        analyzePath = row.analysisFile;
        if (analyzePath.empty() && row.format == "rekordbox") {
            analyzePath = rb::findAnlzPathForTrackId(catalogPath, static_cast<std::uint32_t>(std::stoul(row.sourceId)))
                              .value_or(std::string());
        }
    } catch (const std::exception &) {
        return AnalysisFileNow::Fine;
    }
    if (analyzePath.empty()) {
        return AnalysisFileNow::Fine;
    }
    try {
        bool damaged = false;
        const auto cues =
            rb::readAnalysisFileCues(*rb::anlzSourceForPioneerRoot(catalogPath), analyzePath, nullptr, &damaged);
        if (damaged) {
            return AnalysisFileNow::Damaged;
        }
        return cues ? AnalysisFileNow::Fine : AnalysisFileNow::Gone;
    } catch (const std::exception &) {
        // AnalysisFileUnreadable, or a read that failed on the stick.
        return AnalysisFileNow::Damaged;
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
    if (track.catalogRows.size() > 1) {
        for (const domain::CatalogRowRef &ref : track.catalogRows) {
            if (ref.format == track.format && ref.sourceId == track.sourceId) {
                domain::Track row = rowOf(track, ref);
                if (ref.analysisFile.empty()) {
                    row.analysisFile = track.analysisFile;
                }
                return row;
            }
        }
    }
    return track;
}

// What `track` held in its row `sourceId` of `format` when it was staged:
// that CatalogRowRef, or the track's own values for a track of one row. By
// row, not by format alone: a file listed twice in one catalog has two.
std::optional<domain::TrackAnnotation> stagedAnnotation(const domain::Track &track, const std::string &format,
                                                        const std::string &sourceId)
{
    for (const domain::CatalogRowRef &ref : track.catalogRows) {
        if (ref.format == format && ref.sourceId == sourceId) {
            return ref.annotation;
        }
    }
    if (track.format == format && track.sourceId == sourceId) {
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

// Which of `fields` differ between the two.
AnnotationFields differing(const domain::TrackAnnotation &staged, const domain::TrackAnnotation &now,
                           AnnotationFields fields)
{
    return {.rating = fields.rating && staged.rating != now.rating,
            .comment = fields.comment && staged.comment != now.comment};
}

SinceStaged sinceFrom(AnnotationFields changed, AnnotationFields *changedOut)
{
    if (!changed.rating && !changed.comment) {
        return SinceStaged::Same;
    }
    if (changedOut) {
        changedOut->rating = changedOut->rating || changed.rating;
        changedOut->comment = changedOut->comment || changed.comment;
    }
    return SinceStaged::Changed;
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

// export.pdb's rating byte by track id, from one walk of its track table
// for the whole save: trackRating() walks the table again for each row it
// is asked about (#424). The first row with an id wins, as trackRating()
// finds it.
using PdbRatings = std::map<uint32_t, int>;

const PdbRatings &pdbRatingsAsFound(SaveContext &ctx, const std::string &pioneerRoot)
{
    const std::string pdbPath = pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
    return ctx.sharedForWholeSave<PdbRatings>("staged-check:pdb-ratings:" + application::normalizedPathKey(pdbPath),
                                              [&] {
                                                  auto ratings = std::make_unique<PdbRatings>();
                                                  for (const auto &row : pdbAsFound(ctx, pioneerRoot).trackPathRows()) {
                                                      ratings->emplace(row.id, row.ratingByte);
                                                  }
                                                  return ratings;
                                              });
}

// One row's rating and comment (only `fields`) in its own catalog now,
// against `staged`. Engine's row; export.pdb's rating byte for rekordbox
// (it takes no comment); OneLibrary's row. `catalogPath` is Engine's
// library, or the PIONEER folder for the other two.
SinceStaged rowAnnotationSinceStaged(SaveContext &ctx, const std::string &catalogPath, const std::string &format,
                                     const std::string &sourceId, const std::optional<domain::TrackAnnotation> &staged,
                                     AnnotationFields fields, AnnotationFields *changed)
{
    if (!staged) {
        return SinceStaged::Unreadable;
    }
    if (format == "engine") {
        const std::optional<domain::TrackAnnotation> now = engineReader(ctx, catalogPath).storedAnnotation(sourceId);
        if (!now) {
            return SinceStaged::Unreadable;
        }
        return sinceFrom(differing(*staged, *now, fields), changed);
    }
    if (format == "rekordbox") {
        if (!fields.rating) {
            return SinceStaged::Same;
        }
        const PdbRatings &ratings = pdbRatingsAsFound(ctx, catalogPath);
        const auto byte = ratings.find(static_cast<uint32_t>(std::stoul(sourceId)));
        if (byte == ratings.end()) {
            return SinceStaged::Unreadable;
        }
        // The reader's rule: 0 is no stars.
        const std::optional<int> now = byte->second > 0 ? std::optional<int>(byte->second) : std::nullopt;
        return sinceFrom({.rating = staged->rating != now}, changed);
    }
    if (format == "onelibrary") {
        const OneLibraryAnnotations &now = oneLibraryAnnotations(ctx, catalogPath);
        const auto it = now.find(std::stoll(sourceId));
        if (it == now.end()) {
            return SinceStaged::Unreadable;
        }
        return sinceFrom(differing(*staged, it->second, fields), changed);
    }
    return SinceStaged::Same;
}

SinceStaged oneLibrarySinceStaged(SaveContext &ctx, const std::string &pioneerRoot, const domain::Track &track,
                                  AnnotationFields fields, AnnotationFields *changed)
{
    const std::string id = sourceIdIn(track, "onelibrary");
    const std::optional<domain::TrackAnnotation> staged = stagedAnnotation(track, "onelibrary", id);
    if (!staged || id.empty()) {
        // Not listed there when it was staged: the change writes it only
        // where it is listed, and there is nothing it was chosen against.
        return SinceStaged::Same;
    }
    return rowAnnotationSinceStaged(ctx, pioneerRoot, "onelibrary", id, staged, fields, changed);
}

// Where `a` and `b` hold cues, without where in the track: as many memory
// cues, and the same pads, loops and main cue. What a reading at another
// rate leaves as it is.
bool sameCueSlots(const std::vector<domain::CuePoint> &a, const std::vector<domain::CuePoint> &b)
{
    const auto slotCounts = [](const std::vector<domain::CuePoint> &cues) {
        std::map<std::tuple<int, int, bool>, int> count;
        for (const domain::CuePoint &cue : cues) {
            const bool hot = cue.kind == domain::CuePoint::Kind::Hot;
            ++count[{hot ? 1 : 0, hot ? cue.hotCueNumber : 0, cue.isLoop}];
        }
        return count;
    };
    return slotCounts(a) == slotCounts(b);
}

// Whether the row's analysis files are damaged now the way the writers
// refuse them: cueFilesDamaged() itself, which each change's own check
// asks at apply(). OneLibrary's files are found through the save's shared
// writer, as cuesForRecord() reads its cues here already.
bool cueFilesDamagedNow(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row)
{
    try {
        return cueFilesDamaged(ctx, row.format, QString::fromStdString(catalogPath), row.sourceId);
    } catch (const std::exception &) {
        // A OneLibrary row id that is no number: not damaged, unreadable.
        return false;
    }
}

// One row's cues, as cuesSinceStaged() says it, damage aside.
SinceStaged rowCuesAsStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row)
{
    std::optional<std::vector<domain::CuePoint>> now;
    bool nowAtGuess = false;
    try {
        now = cuesNow(ctx, catalogPath, row);
    } catch (const infrastructure::engine::UnknownEngineRateError &) {
        // An Engine row whose rate nobody knows now (#433): read at the
        // guess the catalog's reader takes, as the page may have read it.
        try {
            now = engineReader(ctx, catalogPath)
                      .storedCues(row.sourceId, infrastructure::engine::FallbackSampleRate);
            nowAtGuess = true;
        } catch (const std::exception &) {
            return SinceStaged::Unreadable;
        }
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
    // Cues placed at a guessed sample rate (#433). Read at the guess both
    // times, they are off by one factor and compared as any others. At the
    // guess one time and at the file's rate the other (the file came or
    // went, or a player analysed the track since), a position says
    // nothing: what needs no rate is compared, the cues' slots, and where
    // those are the same the change's own check of cues at a guess and its
    // writer decide what may be written, and say why. A row that carries
    // no such mark, as a never analysed one whose file gives its rate, is
    // compared as any other.
    nowAtGuess = nowAtGuess || domain::anyCueAtAGuess(*now);
    if (domain::anyCueAtAGuess(row.cues) != nowAtGuess) {
        return sameCueSlots(asStaged(row), *now) ? SinceStaged::Same : SinceStaged::Changed;
    }
    const bool same = domain::sameCuesAsRead(asStaged(row), *now, AsStagedWithinMs, !row.cueRateUnverified);
    if (row.format == "engine" || (same && !now->empty())) {
        return same ? SinceStaged::Same : SinceStaged::Changed;
    }
    // The catalog's reader gives no cues, or some, for an analysis file
    // that does not read, as for one that is gone: an unreadable file is
    // not a track with no cues, and one that did read at staging and does
    // not now cannot be said to be the same.
    const AnalysisFileNow file = analysisFileNow(catalogPath, row);
    if (file == AnalysisFileNow::Damaged && !row.cuesDamaged) {
        return SinceStaged::Unreadable;
    }
    if (same) {
        return SinceStaged::Same;
    }
    if (file == AnalysisFileNow::Gone && now->empty()) {
        return SinceStaged::FileGone;
    }
    return SinceStaged::Changed;
}

// One row's cues, as cuesSinceStaged() says it: a row whose cues are not
// as staged, or do not read, while its analysis files are damaged is
// Damaged, as that is what is known of it.
SinceStaged rowCuesSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                               bool fileGoneIsOwnCase = false)
{
    const SinceStaged since = rowCuesAsStaged(ctx, catalogPath, row);
    if (since == SinceStaged::Same || (since == SinceStaged::FileGone && fileGoneIsOwnCase)) {
        return since;
    }
    return cueFilesDamagedNow(ctx, catalogPath, row) ? SinceStaged::Damaged : since;
}

}  // namespace

domain::Track rowOf(const domain::Track &track, const domain::CatalogRowRef &ref)
{
    domain::Track row = track;
    row.format = ref.format;
    row.sourceId = ref.sourceId;
    row.cues = ref.cues;
    row.cueTimelineShiftMs = ref.cueTimelineShiftMs;
    row.analysisFile = ref.analysisFile;
    row.cuesDamaged = ref.cuesDamaged;
    row.cueRateUnverified = ref.cueRateUnverified;
    row.rating = ref.annotation.rating;
    row.comment = ref.annotation.comment;
    row.catalogRows = {ref};
    return row;
}

SinceStaged annotationSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                                  AnnotationFields fields, AnnotationFields *changed)
{
    if (!fields.rating && !fields.comment) {
        return SinceStaged::Same;
    }
    try {
        const std::optional<domain::TrackAnnotation> staged =
            stagedAnnotation(track, track.format, track.sourceId);
        if (track.format == "engine" || track.format == "onelibrary") {
            return rowAnnotationSinceStaged(ctx, catalogPath, track.format, track.sourceId, staged, fields, changed);
        }
        if (track.format == "rekordbox") {
            const SinceStaged pdb =
                rowAnnotationSinceStaged(ctx, catalogPath, "rekordbox", track.sourceId, staged, fields, changed);
            if (pdb != SinceStaged::Same) {
                return pdb;
            }
            if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(catalogPath)) {
                return oneLibrarySinceStaged(ctx, catalogPath, track, fields, changed);
            }
            return SinceStaged::Same;
        }
    } catch (const std::exception &) {
        return SinceStaged::Unreadable;
    }
    return SinceStaged::Same;
}

std::vector<RowSinceStaged> everyRowSinceStaged(SaveContext &ctx, const domain::Track &track,
                                                const std::function<std::string(const std::string &)> &catalogPathOf,
                                                AnnotationFields fields)
{
    std::vector<RowSinceStaged> changed;
    std::vector<domain::Track> rows;
    if (track.catalogRows.empty()) {
        rows.push_back(track);
    }
    for (const domain::CatalogRowRef &ref : track.catalogRows) {
        rows.push_back(track.catalogRows.size() == 1 ? ownRow(track) : rowOf(track, ref));
        if (track.catalogRows.size() == 1) {
            rows.back().format = ref.format;
            rows.back().sourceId = ref.sourceId;
            // The row's own rating and comment: a fold leaves OneLibrary's
            // out of the Track (withoutOneLibraryAnnotations()) and keeps
            // them on the ref only.
            rows.back().rating = ref.annotation.rating;
            rows.back().comment = ref.annotation.comment;
        }
    }
    for (const domain::Track &row : rows) {
        const std::string path = catalogPathOf(row.format);
        if (path.empty()) {
            changed.push_back({row, SinceStaged::Unreadable, QStringLiteral("cues")});
            continue;
        }
        if (const SinceStaged cues = rowCuesSinceStaged(ctx, path, row); cues != SinceStaged::Same) {
            changed.push_back({row, cues, QStringLiteral("cues")});
            continue;
        }
        AnnotationFields which;
        SinceStaged annotation = SinceStaged::Same;
        try {
            annotation = rowAnnotationSinceStaged(ctx, path, row.format, row.sourceId,
                                                  domain::TrackAnnotation{row.rating, row.comment}, fields, &which);
        } catch (const std::exception &) {
            annotation = SinceStaged::Unreadable;
        }
        if (annotation != SinceStaged::Same) {
            changed.push_back({row, annotation,
                               annotationFieldsText(annotation == SinceStaged::Changed ? which : fields)});
        }
    }
    return changed;
}

void closeStagedTrackReaders(SaveContext &ctx)
{
    if (auto *readers = ctx.sharedForWholeSaveIfPresent<EngineReaders>(EngineReadersKey)) {
        readers->byPath.clear();
    }
}

QString annotationFieldsText(AnnotationFields fields)
{
    if (fields.rating && fields.comment) {
        return QStringLiteral("rating and comment");
    }
    return fields.rating ? QStringLiteral("rating") : QStringLiteral("comment");
}

SinceStaged cuesSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                            bool fileGoneIsOwnCase)
{
    return rowCuesSinceStaged(ctx, catalogPath, ownRow(track), fileGoneIsOwnCase);
}

QString chooseAnewAdvice()
{
    return QStringLiteral("Look at it again on this page and choose anew.");
}

std::vector<PendingChange::NumberedRow> numberedRowsOf(const domain::Track &track, const QString &format,
                                                       const QString &path)
{
    std::vector<PendingChange::NumberedRow> rows;
    if (track.isUnreferenced) {
        return rows;
    }
    const std::string own = format.toStdString();
    const std::string library = path.toStdString();
    if (track.catalogRows.empty()) {
        const std::string from = track.format.empty() ? own : track.format;
        rows.push_back({from, from == own ? library : infrastructure::catalogPathFor(from, library), track.sourceId,
                        track.filePath});
    }
    for (const domain::CatalogRowRef &ref : track.catalogRows) {
        rows.push_back({ref.format, ref.format == own ? library : infrastructure::catalogPathFor(ref.format, library),
                        ref.sourceId, track.filePath});
    }
    return rows;
}

SinceStaged whyCuesNotAsRead(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                             const std::optional<std::vector<domain::CuePoint>> &now)
{
    if (cueFilesDamagedNow(ctx, catalogPath, row)) {
        return SinceStaged::Damaged;
    }
    if (!now) {
        return SinceStaged::Unreadable;
    }
    if (row.format != "engine") {
        // As rowCuesAsStaged() tells them apart.
        const AnalysisFileNow file = analysisFileNow(catalogPath, row);
        if (file == AnalysisFileNow::Damaged && !row.cuesDamaged) {
            return SinceStaged::Unreadable;
        }
        if (file == AnalysisFileNow::Gone && now->empty()) {
            return SinceStaged::FileGone;
        }
    }
    return SinceStaged::Changed;
}

QString changedSinceStagedNote(const std::string &title, const QString &what, SinceStaged since)
{
    const QString name = QString::fromStdString(title);
    switch (since) {
    case SinceStaged::Unreadable:
        return QStringLiteral("%1 was left alone: its %2 could not be read again at Save, so Seabass cannot tell "
                              "what changed on the stick. Look at it again on this page and choose anew.")
            .arg(name, what);
    case SinceStaged::FileGone:
        return QStringLiteral("%1 was left alone: its analysis file is not on the stick any more. Look at it again "
                              "on this page and choose anew.")
            .arg(name);
    case SinceStaged::Damaged:
        return damagedCueFilesNote(title, QString());
    case SinceStaged::Same:
    case SinceStaged::Changed:
        break;
    }
    return QStringLiteral("%1 was left alone: its %2 changed on the stick after you chose this. %3")
        .arg(name, what, chooseAnewAdvice());
}

void noteChangedSinceStaged(SaveContext &ctx, const domain::Track &row, SinceStaged since, const QString &what,
                            const std::string &logTag, const QString &alsoLeftIfDamaged)
{
    const std::string title = row.title.empty() ? row.filename : row.title;
    if (since == SinceStaged::Damaged) {
        noteDamagedCueFiles(ctx, title, row.format, row.sourceId, logTag, alsoLeftIfDamaged);
        return;
    }
    ctx.addSummaryNote(changedSinceStagedNote(title, what, since));
    ctx.log().record(logTag + ": left \"" + title + "\" (" + row.format + ", id=" + row.sourceId + ") alone: its "
                     + what.toStdString()
                     + (since == SinceStaged::Unreadable ? " could not be read again at Save"
                        : since == SinceStaged::FileGone ? "' analysis file is not on the stick any more"
                                                         : " changed on the stick after it was staged"));
}

}  // namespace seabass::gui
