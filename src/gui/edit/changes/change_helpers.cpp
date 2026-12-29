// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/product_names.hpp"

#include <QStringList>

#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

std::vector<std::string> filesWrittenFor(WriteScope scope, const domain::TrackId &track, const QString &root,
                                         SaveContext &ctx)
{
    const std::string &format = track.first;
    const std::string &sourceId = track.second;
    const std::string rootPath = root.toStdString();
    std::vector<std::string> files;

    if (format == "rekordbox") {
        // Cues live in this track's own analysis file. Resolved through the
        // save's shared index when there is one, falling back to the direct
        // lookup exactly as the writers do.
        const auto *index = sharedAnlzPathIndex(ctx, root);
        std::optional<std::string> analyzePath;
        try {
            const auto id = static_cast<std::uint32_t>(std::stoul(sourceId));
            analyzePath = index ? index->pathFor(id)
                                : infrastructure::rekordbox::findAnlzPathForTrackId(rootPath, id);
        } catch (const std::exception &) {
            // Nothing, rather than a path guessed from an id that is not
            // one (corpus_test pins this).
            //
            // What makes it safe is not obvious and is worth writing
            // down, because the shape is the dangerous one: callers back
            // up exactly this list and then write regardless --
            // CopyCuesChange::apply() walks it calling backupOnce() and
            // then calls writeHotCues() whether or not anything came
            // back. An empty list from a FAILURE would therefore be a
            // write with no backup behind it.
            //
            // It is safe only because every writer reached from here does
            // the same lookup and throws on the same input:
            // RekordboxCueWriter::writeHotCues() does its own std::stoul
            // and its own analyzePathFor(), and refuses when either
            // fails. So the write cannot succeed where this failed, and
            // the change fails cleanly instead.
            //
            // That is a coincidence of two call sites agreeing, not a
            // guarantee. A writer that stops needing the analysis path --
            // one that only touched export.pdb or the OneLibrary mirror,
            // both of which this function lists without consulting the
            // lookup at all -- would turn this into a silent unbacked
            // write. Anyone adding one should make this throw instead.
            return {};
        }
        if (scope.cueData && analyzePath) {
            for (const auto &file : infrastructure::rekordbox::rekordboxCueFilesFor(rootPath, *analyzePath)) {
                files.push_back(file);
            }
        }
        if (scope.catalogRows) {
            files.push_back(pathToUtf8(pathFromUtf8(rootPath) / "rekordbox" / "export.pdb"));
        }
        // Only when this workflow actually mirrors there. Presence of the
        // database is not the test -- Sync leaves it alone even when it
        // exists.
        if (scope.oneLibraryMirror && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rootPath)) {
            files.push_back(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(rootPath));
        }
    } else if (format == "engine") {
        // One shared database, whatever the track: the same file every
        // time, deduplicated by the caller.
        files.push_back(pathToUtf8(pathFromUtf8(rootPath) / "Database2" / "m.db"));
    } else {
        files.push_back(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(rootPath));
        // The cues go into the row's analysis files first (#59).
        if (scope.cueData) {
            for (std::string &file : oneLibraryCueFiles(ctx, rootPath, sourceId)) {
                files.push_back(std::move(file));
            }
        }
    }
    return files;
}

QString issueFormat(const domain::LibraryConsistencyIssue &issue)
{
    if (issue.survivor) {
        return QString::fromStdString(issue.survivor->format);
    }
    if (!issue.brokenGroup.empty()) {
        return QString::fromStdString(issue.brokenGroup.front().format);
    }
    return {};
}

QString issueKeyFor(const domain::LibraryConsistencyIssue &issue)
{
    QStringList ids;
    if (issue.survivor) {
        ids << QString::fromStdString(issue.survivor->sourceId);
    }
    for (const auto &broken : issue.brokenGroup) {
        ids << QString::fromStdString(broken.sourceId);
    }
    return issueFormat(issue) + ":" + ids.join('+');
}

namespace
{

// Whether every file one accent apart from `file` is the own of an entry not
// in `issue`, as the scan asks it: `file` is missing then, though such a file
// is there.
bool otherFilesHaveTheirEntries(SaveContext &ctx, const std::string &file, const domain::LibraryConsistencyIssue &issue,
                                const std::string &catalog, const std::string &stickRoot,
                                infrastructure::paths::FolderNames &folders)
{
    const auto spelling = [&](const std::string &path) {
        return infrastructure::paths::spellingBelowStickRoot(stickRoot, path).value_or(path);
    };
    const auto others = infrastructure::paths::otherAccentForms(file, stickRoot, folders);
    if (others.cannotTell || others.files.empty()) {
        return false;
    }
    std::set<std::string> named;
    for (const auto &[id, path] : filesNamedNow(ctx, issueFormat(issue).toStdString(), catalog)) {
        const bool own = std::any_of(issue.brokenGroup.begin(), issue.brokenGroup.end(),
                                     [&](const domain::Track &row) { return row.sourceId == std::to_string(id); });
        if (!own) {
            named.insert(spelling(path));
        }
    }
    return std::all_of(others.files.begin(), others.files.end(),
                       [&](const std::string &other) { return named.contains(spelling(other)); });
}

}  // namespace

bool stillMissing(SaveContext &ctx, const domain::LibraryConsistencyIssue &issue, const QString &catalog)
{
    using Answer = infrastructure::paths::IsItGone::Answer;
    const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(catalog.toStdString());
    infrastructure::paths::FolderNames folders;
    for (const domain::Track &row : issue.brokenGroup) {
        if (row.filePath.empty()) {
            continue;
        }
        infrastructure::paths::IsItGone seen;  // cannot tell
        try {
            const infrastructure::Looked now = infrastructure::lookAt(pathFromUtf8(row.filePath));
            if (now.presence == infrastructure::Presence::There && !now.isFile()) {
                continue;  // a folder in its place plays nothing, as the scan has it
            }
            seen = infrastructure::paths::isItGone(row.filePath, stickRoot, folders);
        } catch (const std::exception &) {
            seen.why = "its path could not be read";
        }
        try {
            if (seen.answer == Answer::OtherName
                && otherFilesHaveTheirEntries(ctx, row.filePath, issue, catalog.toStdString(), stickRoot, folders)) {
                continue;
            }
        } catch (const std::exception &e) {
            ctx.log().record(std::string("consistency: whose file ") + seen.other + " is could not be read: " + e.what());
            seen.answer = Answer::CannotTell;
            seen.why = "the library could not be read again, so whether " + seen.other
                       + " is another entry's file is not known";
        }
        if (seen.answer == Answer::Gone) {
            continue;
        }
        const std::string why = seen.answer == Answer::There ? "the file is there again"
            : seen.answer == Answer::OtherName
            ? "the stick has a file whose name differs only in how an accented letter is written: " + seen.other
            : seen.why;
        ctx.addSummaryNote(QStringLiteral("\"%1\" was left as it was, so its entry was not removed. %2: %3. Scan Library "
                                          "Health again.")
                               .arg(QString::fromStdString(row.title.empty() ? row.filename : row.title),
                                    QString::fromStdString(row.filePath), QString::fromStdString(why)));
        ctx.log().record("consistency: left alone, " + row.filePath + ": " + why);
        return false;
    }
    return true;
}

std::vector<std::string> deviceLibraryCueFiles(SaveContext &ctx, const QString &pioneerRoot, const std::string &sourceId)
{
    const std::string root = pioneerRoot.toStdString();
    std::optional<std::string> analyzePath;
    try {
        const auto id = static_cast<std::uint32_t>(std::stoul(sourceId));
        const auto *index = sharedAnlzPathIndex(ctx, pioneerRoot);
        analyzePath = index ? index->pathFor(id) : infrastructure::rekordbox::findAnlzPathForTrackId(root, id);
    } catch (const std::exception &) {
        return {};
    }
    return analyzePath ? infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath) : std::vector<std::string>{};
}

// A library as the pages name it (FormatLabels.label).
QString formatLabel(const std::string &format)
{
    if (format == "engine") return productName(domain::product_names::kEngineDj);
    if (format == "onelibrary") return QStringLiteral("OneLibrary");
    return QStringLiteral("DeviceLibrary");
}

bool cueFilesDamaged(SaveContext &ctx, const std::string &format, const QString &root, const std::string &sourceId)
{
    std::vector<std::string> files;
    if (format == "rekordbox") {
        // A row id that is no number, or a track the index does not know,
        // lists nothing and so counts as writable here: the writer then
        // fails the save on it with its own message.
        files = deviceLibraryCueFiles(ctx, root, sourceId);
    } else if (format == "onelibrary") {
        std::int64_t contentId = 0;
        try {
            contentId = std::stoll(sourceId);
        } catch (const std::exception &) {
            throw std::runtime_error("The track's OneLibrary row id \"" + sourceId
                                     + "\" is not a number, so its cue points could not be written. Open the stick "
                                       "again and make the change again.");
        }
        // Only files that are there are listed: a missing .EXT fails
        // nothing on OneLibrary (the writer passes it by and writes the
        // cue table alone). A damaged .DAT beside it still counts, as it
        // does for Sync (#275): Analyse again repairs both.
        files = sharedOneLibraryWriter(ctx, root.toStdString()).cueFilesForContent(contentId);
    } else {
        return false;
    }
    return infrastructure::rekordbox::cueFilesState(files) == infrastructure::rekordbox::CueFileState::Damaged;
}

void noteDamagedCueFiles(SaveContext &ctx, const std::string &title, const std::string &format,
                         const std::string &sourceId, const std::string &logTag, const QString &alsoLeft)
{
    ctx.addSummaryNote(damagedCueFilesNote(title, formatLabel(format), alsoLeft));
    ctx.log().record(logTag + ": left track id=" + sourceId + " on " + format
                     + " alone: its analysis file for cues is damaged or empty");
}

QString damagedCueFilesNote(const std::string &title, const QString &libraries, const QString &alsoLeft)
{
    // The note names the library left alone, as the pages name them: the
    // same save may have written the track's cues on another library, so
    // "nothing of the track was changed" can be untrue.
    QString note = libraries.isEmpty()
        ? QStringLiteral("\"%1\" was left alone: its analysis file for cue points is damaged or empty, so its cue "
                         "points were not written.")
              .arg(QString::fromStdString(title))
        : QStringLiteral("\"%1\" was left alone on %2: its analysis file for cue points is damaged or empty, so its "
                         "cue points were not written there.")
              .arg(QString::fromStdString(title), libraries);
    if (!alsoLeft.isEmpty()) {
        note += QLatin1Char(' ') + alsoLeft;
    }
    return note
        + QStringLiteral(" The rest of the save went through. Analyse again repairs the file; then make the change "
                         "again. Library Health looks for other broken files.");
}

bool keptRowInPlusHolds(infrastructure::onelibrary::KeptRowInPlus answer)
{
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    return answer == Kept::NotListed || answer == Kept::RowOfAnotherFile || answer == Kept::TwoSpellings
           || answer == Kept::CannotTell;
}

QString keptRowInPlusProblem(infrastructure::onelibrary::KeptRowInPlus answer)
{
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    switch (answer) {
    case Kept::RowOfAnotherFile:
        return QStringLiteral("OneLibrary lists the copy to keep only under the name of another file");
    case Kept::TwoSpellings:
        return QStringLiteral("OneLibrary lists the copy to keep twice, spelled differently");
    case Kept::CannotTell:
        return QStringLiteral("OneLibrary's entry for the copy to keep could not be read");
    default:
        return QStringLiteral("OneLibrary does not list the copy to keep");
    }
}

QString keptRowInPlusRemedy(infrastructure::onelibrary::KeptRowInPlus answer, bool afterScan)
{
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    switch (answer) {
    case Kept::RowOfAnotherFile:
    case Kept::TwoSpellings:
        // The entry stays as it is until rekordbox writes the library
        // again: a scan would only find it again.
        return QStringLiteral("Scanning again would find the same, as OneLibrary keeps that entry until rekordbox "
                              "exports the library to the stick again. Export it from rekordbox, then scan again.");
    case Kept::CannotTell:
        return QStringLiteral("Check the stick, then scan again.");
    default:
        return afterScan ? QStringLiteral("Export the library from rekordbox to the stick again, then scan again.")
                         : QStringLiteral("Scan again to see how the stick lists it now.");
    }
}

void noteKeptRowInPlusHeld(SaveContext &ctx, const std::string &title,
                           infrastructure::onelibrary::KeptRowInPlus answer,
                           const QString &others, const std::string &logTag)
{
    ctx.addSummaryNote(QStringLiteral("Left \"%1\" as it is: %2, so removing %3 could lose the track there. "
                                      "The rest of the save goes on. %4")
                           .arg(QString::fromStdString(title), keptRowInPlusProblem(answer), others,
                                keptRowInPlusRemedy(answer, false)));
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    ctx.log().record(logTag + ": left \"" + title + "\" alone, OneLibrary's row of the copy to keep "
                     + (answer == Kept::RowOfAnotherFile ? "belongs to another file"
                        : answer == Kept::TwoSpellings   ? "is listed in two spellings"
                        : answer == Kept::CannotTell     ? "could not be read"
                                                         : "is not there"));
}

void noteCuesNotAsRead(SaveContext &ctx, const domain::Track &track, const std::string &side, bool unreadable,
                       const std::string &logTag)
{
    const QString why = unreadable
        ? QStringLiteral("its cues on %1 could not be read, or the track is no longer there")
        : QStringLiteral("its cues on %1 changed after they were read");
    ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: %2. Scan again, then make the change again.")
                           .arg(QString::fromStdString(track.title.empty() ? track.filename : track.title),
                                why.arg(formatLabel(side))));
    ctx.log().record(logTag + ": left track id=" + track.sourceId + " on " + track.format + " alone: the cues on " + side
                     + (unreadable ? " could not be read" : " changed after they were read"));
}

const std::vector<domain::CuePoint> &cuesBeforeSave(SaveContext &ctx, const domain::Track &row,
                                                    const std::vector<domain::CuePoint> &now, bool *first)
{
    using Before = std::map<std::string, std::vector<domain::CuePoint>>;
    auto &before = ctx.sharedForWholeSave<Before>("cues-before-save", [] { return std::make_unique<Before>(); });
    const std::string file = row.format == "engine" ? std::string() : row.analysisFile;
    const auto [it, added] =
        before.try_emplace(file.empty() ? row.format + ":" + row.sourceId : application::normalizedPathKey(file), now);
    if (first != nullptr) {
        *first = added;
    }
    return it->second;
}

void noteStartCuesReplaced(SaveContext &ctx, const std::string &title, const std::string &format,
                           const std::string &sourceId, const std::string &logTag, int scanned, int now)
{
    if (scanned == now) {
        return;
    }
    ctx.addSummaryNote(QStringLiteral("\"%1\" on %2: %3 cue point(s) in its first second were replaced, not the %4 "
                                      "the scan found. Its cue points changed after the scan.")
                           .arg(QString::fromStdString(title), formatLabel(format))
                           .arg(now)
                           .arg(scanned));
    ctx.log().record(logTag + ": replaced " + std::to_string(now) + " cue(s) in the first second of track id="
                     + sourceId + " on " + format + ", " + std::to_string(scanned) + " at the scan");
}

std::vector<std::int64_t> mirrorIntoRowsSharingFiles(SaveContext &ctx,
                                                     infrastructure::onelibrary::OneLibraryCueWriter &mirror,
                                                     const std::string &pioneerRoot, const std::string &filePath,
                                                     const std::vector<std::string> &written,
                                                     const std::vector<domain::CuePoint> &cues,
                                                     const std::vector<infrastructure::rekordbox::MovedCue> &moved,
                                                     const std::string &logTag, const std::string &backupLabel)
{
    // By the files, not the path: a row naming them under another
    // spelling of the path is one cue list with this row all the same
    // (OneLibraryCueWriter::contentIdsSharingFiles()), so whether
    // OneLibrary lists the path is asked only to say why nothing was.
    const std::vector<std::int64_t> sharing = mirror.contentIdsSharingFiles(filePath, written);
    if (sharing.empty()) {
        ctx.log().record(mirror.hasTrackAtPath(filePath)
                             ? logTag + ": no OneLibrary row of this file names the analysis files just written; nothing mirrored"
                             : logTag + ": OneLibrary does not list this file; nothing to mirror");
        return sharing;
    }
    if (!backupLabel.empty()) {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot), backupLabel);
    }
    // A read-back that cannot be made does not throw out of here: the
    // writer records it (unmadeReadBacks(), and the handler below) and
    // returns normally, so the change carries on (#161).
    mirror.writeCuesForContents(sharing, cues, moved);
    return sharing;
}

std::vector<std::int64_t> writeOneLibraryRow(infrastructure::onelibrary::OneLibraryCueWriter &writer,
                                             std::int64_t contentId, const std::vector<domain::CuePoint> &cues,
                                             const std::vector<infrastructure::rekordbox::MovedCue> &moved)
{
    // The rows beside it get this row's cue list in their cue tables
    // without their tables being checked, by decision: they name the same
    // analysis file, and the file is the truth. It is what the players
    // read (the table is read by none) and what Seabass reads a row's cues
    // from (OneLibraryReader), so a change checking this row's cues as
    // read has checked theirs. A sibling's table that differs from the
    // file is a stale copy, not cues of its own to be asked about: nothing
    // shows them, and the write brings it in line. Each row keeps its own
    // colour indices where its table had a cue at the slot
    // (writeCueRows()). A row naming another file is never among these.
    const std::vector<std::int64_t> rows = writer.contentIdsWithAnalysisOf(contentId);
    // A read-back that cannot be made is recorded on the writer and this
    // returns normally (#161); the save loop reads the note after apply()
    // and says it in the summary.
    writer.writeCuesForContents(rows, cues, moved);
    return rows;
}

std::optional<RowOfAnotherFile> rowOfAnotherFileNaming(const std::vector<std::string> &datPaths,
                                                       const std::string &pioneerRoot, const std::string &audioFile,
                                                       const infrastructure::rekordbox::PdbRowWriter *pdb,
                                                       const std::vector<std::uint32_t> &ownPdbIds,
                                                       infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary,
                                                       const std::vector<std::int64_t> &ownContentIds)
{
    if (pdb) {
        for (const std::string &dat : datPaths) {
            for (const std::uint32_t id : pdb->trackIdsNamingAnalysisFile(dat)) {
                if (std::find(ownPdbIds.begin(), ownPdbIds.end(), id) != ownPdbIds.end()) {
                    continue;
                }
                // Only now, for the words: the stored path of that row.
                RowOfAnotherFile row{"rekordbox", dat, {}};
                for (const auto &[rowId, path] : pdb->trackFilePaths()) {
                    if (rowId == id) {
                        row.audioFile = path;
                        break;
                    }
                }
                return row;
            }
        }
    }
    if (oneLibrary) {
        // A row the keyed lookup left out may still be the track's own in
        // another spelling: contentIdsForFile() takes the exact spelling
        // alone where there is one, so a row storing "/Contents/x/track.mp3"
        // beside "/Contents/X/Track.mp3" is not among `ownContentIds`. It
        // is the track's own by the rule export.pdb's rows are found by
        // (PdbRowWriter::trackIdsForFile(), and the restore's prepare): the
        // stored path joined as the readers join it has the audio file's
        // normalizedPathKey, and the stick's folders say it is that file.
        const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(pioneerRoot);
        infrastructure::paths::FolderNames folders;
        const auto ofTheFile = [&](const std::optional<std::string> &stored) {
            if (!stored) {
                return false;
            }
            std::string joined;
            try {
                joined = infrastructure::rekordbox::trackFilePathOnStick(stickRoot, *stored);
                if (application::normalizedPathKey(joined) != application::normalizedPathKey(audioFile)) {
                    return false;
                }
            } catch (const std::exception &) {
                return false;
            }
            return infrastructure::paths::isRowOfFile(joined, audioFile, folders) == std::optional<bool>(true);
        };
        for (const std::string &dat : datPaths) {
            // By the set's keys, as export.pdb's rows are found: a row
            // storing the path in other letters, or naming the .2EX, names
            // the set all the same (#176).
            for (const std::int64_t id : oneLibrary->contentIdsNamingAnalysisSet(dat)) {
                if (std::find(ownContentIds.begin(), ownContentIds.end(), id) != ownContentIds.end()) {
                    continue;
                }
                const std::optional<std::string> stored = oneLibrary->storedPathOf(id);
                if (!ofTheFile(stored)) {
                    return RowOfAnotherFile{"onelibrary", dat, stored.value_or(std::string())};
                }
            }
        }
    }
    return std::nullopt;
}

QString rowOfAnotherFileWords(const RowOfAnotherFile &row)
{
    if (row.audioFile.empty()) {
        return QStringLiteral("a row that names no audio file");
    }
    const std::size_t slash = row.audioFile.find_last_of("/\\");
    const std::string name = slash == std::string::npos ? row.audioFile : row.audioFile.substr(slash + 1);
    return QStringLiteral("\"%1\"").arg(QString::fromStdString(name.empty() ? row.audioFile : name));
}

RowsByAnalysisFile rowsByAnalysisFile(const std::optional<std::vector<domain::Track>> &deviceLibrary,
                                      const std::optional<std::vector<domain::Track>> &oneLibrary)
{
    RowsByAnalysisFile rows;
    for (const auto *catalog : {&deviceLibrary, &oneLibrary}) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            if (row.analysisFile.empty()) {
                continue;
            }
            const std::vector<std::string> keys = infrastructure::rekordbox::analysisFileSetKeys(row.analysisFile);
            if (!keys.empty()) {
                rows[keys.front()].push_back({row.filePath, row.title, row.artist});
            }
        }
    }
    return rows;
}

namespace
{

// Whether a row naming `rowFile` is a row of the audio file `file`, by the
// rule PdbRowWriter::trackIdsForFile() finds a file's rows by (#152): the
// same normalizedPathKey, unless the stick's folders say the two spellings
// are two files, or cannot tell. A row naming no audio file is another's: what it shows
// is not known to be this track's.
bool rowOfFile(const std::string &rowFile, const std::string &file, infrastructure::paths::FolderNames &folders)
{
    if (rowFile.empty() || file.empty()
        || application::normalizedPathKey(rowFile) != application::normalizedPathKey(file)) {
        return false;
    }
    return infrastructure::paths::isRowOfFile(rowFile, file, folders) == std::optional<bool>(true);
}

// A track as the page names one: "\"Title, Artist\"", the file's name
// where the row has no title.
std::string trackWords(const AnalysisNamingRow &row)
{
    if (row.filePath.empty() && row.title.empty()) {
        return "a row that names no audio file";
    }
    const std::string title = row.title.empty() ? pathToUtf8(pathFromUtf8(row.filePath).filename()) : row.title;
    return "\"" + (row.artist.empty() ? title : title + ", " + row.artist) + "\"";
}

}  // namespace

std::string sharedWithAnotherTrack(const std::vector<std::string> &datPaths, const std::string &filePath,
                                   const RowsByAnalysisFile &rows, infrastructure::paths::FolderNames &folders,
                                   const std::string &doing)
{
    for (const std::string &dat : datPaths) {
        const std::vector<std::string> keys = infrastructure::rekordbox::analysisFileSetKeys(dat);
        const auto naming = keys.empty() ? rows.end() : rows.find(keys.front());
        if (naming == rows.end()) {
            continue;
        }
        std::vector<const AnalysisNamingRow *> others;
        std::set<std::string> seen;
        for (const AnalysisNamingRow &row : naming->second) {
            if (!rowOfFile(row.filePath, filePath, folders)
                && seen.insert(row.filePath.empty() ? std::string() : application::normalizedPathKey(row.filePath)).second) {
                others.push_back(&row);
            }
        }
        if (others.empty()) {
            continue;
        }
        if (others.size() == 1) {
            return "its analysis file " + dat + " is also the analysis file of " + trackWords(*others.front()) + ", so "
                   + doing + " would change that track's beat grid and waveform too; Seabass leaves both as they are";
        }
        return "its analysis file " + dat + " is also the analysis file of " + trackWords(*others.front()) + " and "
               + std::to_string(others.size() - 1) + (others.size() == 2 ? " more track" : " more tracks") + ", so "
               + doing + " would change their beat grids and waveforms too; Seabass leaves them all as they are";
    }
    return {};
}

QString mirrorCuesToSharingRowsOrExplain(infrastructure::onelibrary::OneLibraryCueWriter &mirror,
                                         const std::string &filePath, const std::vector<std::string> &written,
                                         const std::vector<domain::CuePoint> &cues, SaveContext &ctx,
                                         const std::string &logTag, const QString &what)
{
    try {
        if (!mirrorIntoRowsSharingFiles(ctx, mirror, {}, filePath, written, cues, {}, logTag, {}).empty()) {
            recordCuesLeftOut(ctx, filePath, {}, cues);
            ctx.log().record(logTag + ": also wrote into OneLibrary");
        }
        return {};
    } catch (const std::exception &e) {
        ctx.log().record(logTag + ": OneLibrary write failed: " + e.what());
        return QStringLiteral("Could not %1 in Device Library Plus: %2. The save stops here and puts back "
                              "what this change wrote, so DeviceLibrary and Device Library Plus stay in "
                              "agreement.")
            .arg(what, QString::fromUtf8(e.what()));
    }
}

namespace
{
// The tracks and left-out cues already said in this save's log.
struct CuesLeftOutSaid
{
    std::set<std::string> said;
};

std::string cueKey(const domain::CuePoint &cue)
{
    std::ostringstream key;
    key << static_cast<int>(cue.kind) << ':' << cue.hotCueNumber << ':' << cue.positionMs << ':' << cue.isLoop << ':'
        << cue.loopEndMs;
    return key.str();
}
}  // namespace

void recordCuesLeftOut(SaveContext &ctx, const std::string &filePath, const std::string &sourceId,
                       const std::vector<domain::CuePoint> &cues)
{
    const infrastructure::rekordbox::CuesWithNoPlace counted = infrastructure::rekordbox::cuesWithNoPlace(cues);
    if (counted.total() == 0) {
        return;
    }
    const std::string relative = application::stickRelativePathOf(filePath, ctx.stickRoot());
    const std::string track = !relative.empty() ? relative : !filePath.empty() ? filePath : "track id=" + sourceId;
    // The same cues of the same track said once, whichever writer or
    // change of this save left them out.
    std::string key = track;
    for (const auto &cue : cues) {
        if (infrastructure::rekordbox::cuesWithNoPlace({cue}).total() > 0) {
            key += '|' + cueKey(cue);
        }
    }
    auto &said = ctx.sharedForWholeSave<CuesLeftOutSaid>("cues-left-out-said",
                                                         []() { return std::make_unique<CuesLeftOutSaid>(); });
    if (!said.said.insert(key).second) {
        return;
    }
    std::vector<std::string> why;
    if (counted.beforeStart > 0) {
        why.push_back(std::to_string(counted.beforeStart) + " before the start of the track");
    }
    if (counted.notATime > 0) {
        why.push_back(std::to_string(counted.notATime) + " at a time that is not a number");
    }
    if (counted.pastTheField > 0) {
        why.push_back(std::to_string(counted.pastTheField) + " later than the analysis files can hold");
    }
    std::string line = std::to_string(counted.total()) + " cue point(s) of " + track
        + " have no place on the track and were left out:";
    for (std::size_t i = 0; i < why.size(); ++i) {
        line += (i == 0 ? " " : ", ") + why[i];
    }
    ctx.log().record(line);
}

QString junkKeyFor(const domain::Track &track)
{
    return QString::fromStdString(track.format) + ":" + QString::fromStdString(track.sourceId);
}

QString describeCues(const std::vector<domain::CuePoint> &cues)
{
    int hot = 0;
    int memory = 0;
    for (const auto &cue : cues) {
        (cue.kind == domain::CuePoint::Kind::Hot ? hot : memory)++;
    }
    QString result = QString("%1 hot").arg(hot);
    if (memory > 0) {
        result += QString(", %1 memory").arg(memory);
    }
    return result;
}

// Holds the index plus whether building it failed, so a catalog that
// cannot be read is not retried once per item.
namespace
{
struct SharedAnlzIndex
{
    std::unique_ptr<infrastructure::rekordbox::AnlzPathIndex> index;
};
}  // namespace

namespace
{
// One key however the root is spelled: the change that points rows and the
// change that writes cue points may be given it differently.
std::string rootKey(const QString &pioneerRoot)
{
    std::string root = seabass::pathToUtf8(seabass::pathFromUtf8(pioneerRoot.toStdString()).lexically_normal());
    while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) {
        root.pop_back();
    }
    return application::normalizedPathKey(root);
}
}  // namespace

namespace
{
// The repoints of the changes of this save that landed (#551 review,
// S11): the index is closed with a change that is rolled back, and built
// again from export.pdb on the stick, which a save writing a scratch copy
// has not changed yet.
struct LandedRepoints
{
    std::vector<std::pair<std::uint32_t, std::string>> pdb;
};

infrastructure::rekordbox::AnlzPathIndex *sharedAnlzPathIndexToChange(SaveContext &ctx, const QString &pioneerRoot)
{
    SharedAnlzIndex &shared = ctx.shared<SharedAnlzIndex>(
        "anlz-index:" + rootKey(pioneerRoot), [&]() {
            auto holder = std::make_unique<SharedAnlzIndex>();
            try {
                holder->index = std::make_unique<infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot.toStdString());
                if (const auto *landed = ctx.sharedForWholeSaveIfPresent<LandedRepoints>("anlz-repoints:" + rootKey(pioneerRoot))) {
                    for (const auto &[id, analyzePath] : landed->pdb) {
                        holder->index->repoint(id, analyzePath);
                    }
                }
            } catch (const std::exception &e) {
                // Not fatal: every caller falls back to looking one id up
                // at a time, which is what it did before this existed.
                ctx.log().record(std::string("could not index analysis paths, falling back to per-track lookups: ")
                                 + e.what());
            }
            return holder;
        });
    return shared.index.get();
}
}  // namespace

const infrastructure::rekordbox::AnlzPathIndex *sharedAnlzPathIndex(SaveContext &ctx, const QString &pioneerRoot)
{
    return sharedAnlzPathIndexToChange(ctx, pioneerRoot);
}

namespace
{
// Null when it could not be read, which is not tried again for every row.
struct SharedOneLibraryAnalysis
{
    std::optional<std::map<std::int64_t, std::string>> paths;
};
}  // namespace

std::vector<std::string> oneLibraryCueFiles(SaveContext &ctx, const std::string &pioneerRoot, const std::string &sourceId)
{
    std::int64_t row = 0;
    try {
        row = std::stoll(sourceId);
    } catch (const std::exception &) {
        return {};  // no row: the writer refuses such an id itself
    }
    const auto &shared = ctx.sharedForWholeSave<SharedOneLibraryAnalysis>(
        "onelibrary-analysis:" + rootKey(QString::fromStdString(pioneerRoot)), [&]() {
            auto holder = std::make_unique<SharedOneLibraryAnalysis>();
            try {
                holder->paths = infrastructure::onelibrary::oneLibraryAnalysisPaths(pioneerRoot);
            } catch (const std::exception &e) {
                ctx.log().record(std::string("could not read which analysis files OneLibrary names: ") + e.what());
            }
            return holder;
        });
    if (!shared.paths) {
        return {};
    }
    const auto named = shared.paths->find(row);
    if (named == shared.paths->end()) {
        return {};
    }
    // As the writer decides it: without the .EXT it writes neither file, and
    // one that cannot be looked at is named, so that its backup says so.
    const auto ext = infrastructure::lookAt(pathFromUtf8(infrastructure::rekordbox::extAnlzPath(pioneerRoot, named->second)));
    if (!ext.isFile() && !ext.cannotTell()) {
        return {};
    }
    return infrastructure::rekordbox::rekordboxCueFilesFor(pioneerRoot, named->second);
}

void analysisPathsRepointed(SaveContext &ctx, const QString &pioneerRoot, const std::vector<std::uint32_t> &pdbIds,
                            const std::vector<std::int64_t> &oneLibraryIds, const std::string &analyzePath)
{
    if (!pdbIds.empty()) {
        // Built now if no change asked for it yet: built later, it would
        // read export.pdb where it is, and a save that writes a scratch
        // copy has the new rows there only.
        if (auto *index = sharedAnlzPathIndexToChange(ctx, pioneerRoot)) {
            for (const std::uint32_t id : pdbIds) {
                index->repoint(id, analyzePath);
            }
        }
        // Kept for an index built again later in the save, once this
        // change has landed; rolled back, it closes the index with it.
        const std::string key = "anlz-repoints:" + rootKey(pioneerRoot);
        ctx.onThisChangeEnd([&ctx, key, pdbIds, analyzePath](bool done) {
            if (!done) {
                return;
            }
            auto &landed = ctx.sharedForWholeSave<LandedRepoints>(key, [] { return std::make_unique<LandedRepoints>(); });
            for (const std::uint32_t id : pdbIds) {
                landed.pdb.emplace_back(id, analyzePath);
            }
        });
    }
    if (!oneLibraryIds.empty()) {
        auto *shared = ctx.sharedForWholeSaveIfPresent<SharedOneLibraryAnalysis>("onelibrary-analysis:" + rootKey(pioneerRoot));
        if (shared && shared->paths) {
            // For the whole save: what a change that does not land
            // repointed goes back with it.
            std::vector<std::pair<std::int64_t, std::optional<std::string>>> was;
            for (const std::int64_t id : oneLibraryIds) {
                const auto found = shared->paths->find(id);
                was.emplace_back(id, found == shared->paths->end() ? std::nullopt : std::optional<std::string>(found->second));
                (*shared->paths)[id] = analyzePath;
            }
            ctx.onThisChangeEnd([shared, was](bool done) {
                if (done || !shared->paths) {
                    return;
                }
                for (const auto &[id, path] : was) {
                    if (path) {
                        (*shared->paths)[id] = *path;
                    } else {
                        shared->paths->erase(id);
                    }
                }
            });
        }
    }
}

namespace
{
std::string oneLibraryWriterKey(const std::string &pioneerRoot)
{
    return "onelibrary-writer:" + application::normalizedPathKey(pioneerRoot);
}
}  // namespace

infrastructure::onelibrary::OneLibraryCueWriter *existingOneLibraryWriter(SaveContext &ctx,
                                                                           const std::string &pioneerRoot)
{
    return ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(oneLibraryWriterKey(pioneerRoot));
}

infrastructure::onelibrary::OneLibraryCueWriter &sharedOneLibraryWriter(
    SaveContext &ctx, const std::string &pioneerRoot, const std::optional<std::string> &realStickRoot)
{
    // Keyed on the database being written, not on the feature: two
    // features staging into the same library in one save must share the
    // connection, not open a second one against the same file.
    // normalizedPathKey, not the raw string: callers reach this by several
    // routes (m_path, session.writeRoot(), realRoot, fc.pioneerRoot), and a
    // trailing slash or any other spelling would open a second writer
    // against one exportLibrary.db -- the staleness abort this exists to
    // prevent, on somebody else's machine.
    const std::string key = oneLibraryWriterKey(pioneerRoot);
    // The checkpoint hangs off creation, not off FormatWriteSession: this
    // format gets a scratch copy only in a save of playlist edits alone
    // (see below), otherwise that session's commit() returns before it
    // could do anything, and it holds no reference to this writer either
    // way. make() runs once per key per
    // save, so the hook is registered once however many features mirror.
    bool created = false;
    // A save of playlist edits alone writes a scratch copy of the database
    // when that is cheaper (sharedFormatWriteSession()), and the writer is
    // pointed at it -- still under the live key, so every change of the
    // save finds the same one. Only for a caller that names the live
    // database: one that passes realStickRoot has pointed it somewhere
    // already. And only while no writer is open under the key yet: one
    // made earlier in this save (RestoreMetadataChange makes it with
    // realStickRoot, on the stick's own file) is the one every caller
    // gets, so a copy taken now would never be written, and its commit
    // would put the untouched copy over what that writer wrote.
    FormatWriteSession *scratch = nullptr;
    if (!realStickRoot && ctx.playlistEditsOnly("onelibrary") && existingOneLibraryWriter(ctx, pioneerRoot) == nullptr) {
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "onelibrary", pioneerRoot, ctx.changesWriting("onelibrary"), "playlist");
        if (session.usesScratch()) {
            scratch = &session;
            session.requireOneLibraryWriterUnder(key);
            // Counted once, by the change that opens the writer on the
            // copy: so a cancelled save still commits what landed, and a
            // change that is rolled back takes its count back with it. The
            // writer goes with that rollback, so the next change to ask
            // opens one again and counts again.
            session.noteItemApplied();
        }
    }
    // Whether the writer this change gets is on the stick's own file: a
    // new one unless it is being pointed at the copy, one made by an
    // earlier change of the save wherever that change put it.
    bool onLiveFile = scratch == nullptr;
    if (const auto *existing = existingOneLibraryWriter(ctx, pioneerRoot)) {
        onLiveFile = application::normalizedPathKey(existing->dbPath())
            == application::normalizedPathKey(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot));
    }
    // A playlist edit written straight into the stick's exportLibrary.db:
    // the save measures this change's time as OneLibrary's per-edit cost.
    if (onLiveFile && !realStickRoot && ctx.playlistEditsOnly("onelibrary")) {
        ctx.noteOneLibraryEditDirect();
    }
    // The stick's own exportLibrary.db is opened and written: the undo copy
    // running alongside the save is complete first.
    if (onLiveFile) {
        ctx.joinUndoCopy();
    }
    const std::string writtenDb = scratch ? infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(scratch->writeRoot())
                                          : infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot);
    // On the copy, the stick the analysis files are on is still the real
    // one: the parent of the PIONEER folder.
    std::string writerRoot = pioneerRoot;
    std::optional<std::string> writerStickRoot = realStickRoot;
    if (scratch) {
        fs::path pioneer = pathFromUtf8(pioneerRoot).lexically_normal();
        if (!pioneer.has_filename()) {
            pioneer = pioneer.parent_path();
        }
        writerRoot = scratch->writeRoot();
        writerStickRoot = pathToUtf8(pioneer.parent_path());
    }
    auto &writer = ctx.shared<infrastructure::onelibrary::OneLibraryCueWriter>(key, [&]() {
        created = true;
        return std::make_unique<infrastructure::onelibrary::OneLibraryCueWriter>(writerRoot, writerStickRoot);
    });
    if (created) {
        // A copy of this database being written is committed only if this
        // writer is on it (FormatWriteSession::commit()).
        if (auto *session = existingFormatWriteSession(ctx, "onelibrary", pioneerRoot)) {
            session->noteOneLibraryWriterMadeOn(writtenDb);
        }
        // Its cue writes land in the stick's analysis files as well as in
        // exportLibrary.db (#59), and those files are not the database a
        // caller backs up before it writes. A change declares the ones its
        // row names (filesWrittenFor()), so they are in the backup by now;
        // any other is backed up here, once per save, just before the
        // writer first touches it, so Undo and a rolled-back change put it
        // back with the rest. None is copied twice.
        writer.setBeforeCueFileWrite([&ctx](const std::string &file) { ctx.backupOnce(file, "onelibrary-cues"); });
        // A write whose read-back could not be made is "written, could not
        // be checked" (#161): the writer records it and returns normally,
        // and the save loop reads these notes after apply() and puts them
        // in the summary.
        writer.setUnmadeReadBackHandler([&ctx](const std::string &detail) {
            ctx.noteOneLibraryWrittenUnchecked(QString::fromStdString(detail));
        });
        // A cue that went while a hot cue bank list held it (#452): the
        // save says so in its summary, as above.
        writer.setBankLinkDroppedHandler([&ctx](const std::string &detail) {
            ctx.noteOneLibraryBankLinkDropped(QString::fromStdString(detail));
        });
        // So a rolled-back save folds THIS database, whatever the change
        // that failed happened to touch.
        ctx.noteWalDatabase(
            writtenDb,
            [](const std::string &db) { return infrastructure::onelibrary::OneLibraryCueWriter::foldLogOf(db); },
            [&ctx, key]() {
                auto *live = ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(key);
                return live != nullptr && live->hasWritten();
            });
        // How its connections close without a checkpoint, in a database
        // another program changed while the save waited (#514): asked by
        // whatever closes the writers, a rollback included.
        ctx.noteLogLeftAloneBy(writtenDb, [&ctx, key]() {
            auto *live = ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(key);
            return live == nullptr || live->leaveLogAlone();
        });
        // Looked up by key rather than captured by reference: a rolled
        // back change destroys every shared() writer (SaveContext::
        // rollBackChange) before the hooks run, so on that path there is
        // nothing to fold and sharedIfPresent() says so; a captured
        // reference would dangle instead.
        ctx.onFinish([&ctx, key, onLiveFile](bool ok) {
            if (auto *live = ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(key)) {
                // Folded on every path, cancelled or not: rows that landed
                // belong in the database rather than in a log, and a fold
                // that did not happen is a warning the save carries either
                // way. ok is unused now -- the answer does not depend on it.
                (void)ok;
                // Not into a database another program wrote while the save
                // waited (#514): the log stays, and the end of the save says
                // so. Asked here, before the fold, which is the moment this
                // writer would play its log into theirs.
                if (onLiveFile && ctx.changedByOthers(live->dbPath())) {
                    ctx.leaveLogAloneOf(live->dbPath());
                    live->finishWriting();
                    return;
                }
                // On the stick's own file the fold is a cost of writing
                // edits one by one, which the next save plans with.
                const bool measure = onLiveFile && live->hasWritten();
                const auto started = std::chrono::steady_clock::now();
                live->finishWriting();
                if (measure) {
                    ctx.noteFoldMeasured(
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
                }
            }
        });
    }
    return writer;
}

namespace
{

// One stick's lead-ins for a save: the probe the Cues stage uses and the
// cache in front of it. Held through a shared_ptr by every writer's
// source, so a writer that outlives the save's resources still answers.
struct SaveLeadIns
{
    explicit SaveLeadIns(const std::string &stickRoot)
        : rates(std::make_shared<Rates>(stickRoot)),
          drops(std::make_shared<infrastructure::engine::LibdjinteropEngineCueWriter::LeadInShiftDrops>())
    {
    }

    struct Rates
    {
        explicit Rates(const std::string &stickRoot) : cache(stickRoot, probe) {}
#ifdef SEABASS_HAVE_TAGLIB
        infrastructure::audio::TagLibMetadataProbe probe;
#else
        application::NullTrackMetadataProbe probe;
#endif
        infrastructure::local::CachedSampleRates cache;
        // See useAudioFileAs(): by keyOf() of the name the rows have.
        std::map<std::string, std::string> storedAs;
        static std::string keyOf(const std::string &file)
        {
            return application::normalizedPathKey(pathToUtf8(pathFromUtf8(file).lexically_normal()));
        }
        std::string fileFor(const std::string &file) const
        {
            if (storedAs.empty()) {
                return file;
            }
            const auto stored = storedAs.find(keyOf(file));
            return stored != storedAs.end() && infrastructure::lookAt(pathFromUtf8(file)).notThere() ? stored->second : file;
        }
    };
    std::shared_ptr<Rates> rates;
    // What every writer of this stick left out of the save for the
    // lead-in shift (#50), said once the save has landed.
    std::shared_ptr<infrastructure::engine::LibdjinteropEngineCueWriter::LeadInShiftDrops> drops;
};

SaveLeadIns &saveLeadInsOf(SaveContext &ctx, const std::string &realEngineLibraryPath)
{
    const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(realEngineLibraryPath);
    const std::string key = "engine-lead-ins:" + application::normalizedPathKey(stickRoot);
    bool created = false;
    // For the whole save: a rolled-back change does not make what the
    // cache learned about a file untrue.
    auto &leadIns = ctx.sharedForWholeSave<SaveLeadIns>(key, [&]() {
        created = true;
        return std::make_unique<SaveLeadIns>(stickRoot);
    });
    if (created) {
        ctx.onFinish([&ctx, key](bool) {
            if (auto *live = ctx.sharedForWholeSaveIfPresent<SaveLeadIns>(key)) {
                // A read-only or full stick costs a probe next time.
                live->rates->cache.save();
            }
        });
        // A warning on the save, the channel its outcome has for what it
        // could not do: the cues were the user's and are not on Engine,
        // and the save otherwise reads as having written them. Only for
        // changes that landed: a failed save went back whole.
        ctx.onAfterCommit([drops = leadIns.drops](const SaveContext::AfterCommit &after) {
            if (after.appliedIds.isEmpty()) {
                return;
            }
            const std::string said = infrastructure::engine::describeLeadInShiftDrops(drops->memoryCues, drops->loops);
            if (!said.empty()) {
                throw std::runtime_error(said);
            }
        });
    }
    return leadIns;
}

}  // namespace

void useSaveRates(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineReader &reader,
                  const std::string &realEngineLibraryPath)
{
    const auto rates = saveLeadInsOf(ctx, realEngineLibraryPath).rates;
    reader.setSampleRateSource([rates](const std::string &file) { return rates->cache.rateOrStartOf(rates->fileFor(file)); });
    reader.setLeadInSource([rates](const std::string &file) { return rates->cache.leadInOf(rates->fileFor(file)); });
}

void useAudioFileAs(SaveContext &ctx, const std::string &realEngineLibraryPath, const std::string &file,
                    const std::string &stored)
{
    auto &rates = *saveLeadInsOf(ctx, realEngineLibraryPath).rates;
    rates.storedAs[rates.keyOf(file)] = stored;
}

void requirePlacedCues(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                       const std::vector<domain::CuePoint> &cues)
{
    if (!domain::anyCueAtAGuess(cues)) {
        return;
    }
    const auto rates = saveLeadInsOf(ctx, catalogPath).rates;
    infrastructure::engine::refuseCuesReadAtAGuess(
        cues, track.title.empty() ? track.filename : track.title,
        [&](const std::string &file) { return rates->cache.rateOrStartOf(rates->fileFor(file)); });
}

void useSaveLeadIns(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineCueWriter &writer,
                    const std::string &realEngineLibraryPath)
{
    SaveLeadIns &leadIns = saveLeadInsOf(ctx, realEngineLibraryPath);
    writer.countLeadInShiftDropsInto(leadIns.drops);
    writer.setLeadInSource([rates = leadIns.rates](const std::string &file) { return rates->cache.leadInOf(rates->fileFor(file)); });
    // And the rate of a row that holds none, as the catalog's Cues stage
    // asked it: read and written at one rate (#433).
    writer.setSampleRateSource([rates = leadIns.rates](const std::string &file) { return rates->cache.rateOf(rates->fileFor(file)); });
}

std::optional<std::int64_t> engineId(const std::string &sourceId)
{
    if (sourceId.empty() || sourceId.size() > 18
        || !std::all_of(sourceId.begin(), sourceId.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    const std::int64_t id = std::stoll(sourceId);
    return id > 0 ? std::optional(id) : std::nullopt;
}

QString quotedPath(const std::string &path)
{
    return QStringLiteral("\"%1\"").arg(QString::fromStdString(path));
}

QString engineRowWriteRefusal(const QString &enginePath)
{
    if (enginePath.isEmpty()) {
        return QStringLiteral("No Engine library is known for this stick.");
    }
    const std::filesystem::path library = pathFromQString(enginePath);
    std::error_code ec;
    if (std::filesystem::is_regular_file(library / "Database2" / "m.db", ec)) {
        return {};
    }
    if (std::filesystem::is_regular_file(library / "m.db", ec)) {
        return QStringLiteral("%1 is an Engine 1.x library. Seabass adds and removes rows in Engine 2.x and 3.x "
                              "libraries only.")
            .arg(enginePath);
    }
    return QStringLiteral("There is no Engine library at %1.").arg(enginePath);
}

namespace
{
// One key for every spelling of the catalog path. A change carries the
// path a page gave it, the save loop reads it back off the context, and
// on Windows the two can differ in separators or a trailing one; a
// session that is not found under the second spelling would be opened
// twice, and two writers on one database inside one save is the bug
// the whole-save sharing exists to prevent.
std::string writeSessionKey(const std::string &format, const std::string &catalogPath)
{
    return "write-session:" + application::normalizedPathKey(FormatWriteSession::databaseFileFor(format, catalogPath));
}
}  // namespace

FormatWriteSession &sharedFormatWriteSession(SaveContext &ctx, const std::string &format,
                                              const std::string &catalogPath, int itemCountHint,
                                              const std::string &label, int closesPerItem)
{
    // The database, not the feature -- see the header for what went
    // wrong while this was keyed the other way.
    const std::string key = writeSessionKey(format, catalogPath);
    // OneLibrary gets no scratch copy, whatever it was asked for, except
    // in a save of playlist edits alone (below).
    //
    // exportLibrary.db is a WAL database (PRAGMA journal_mode reports
    // "wal" on the committed fixture). A save holds its writers open
    // across the commit, and in WAL mode the committed rows sit in
    // exportLibrary.db-wal until something checkpoints them -- while
    // FormatWriteSession commits by copying the single .db file back.
    // So a scratch copy loses this format's writes twice over: what
    // went through the scratch is stranded in a -wal file nobody
    // copies, and what went to the real file is overwritten by the
    // copy. Both were measured, the second by a test that had been
    // passing only because its fixture was not WAL.
    //
    // Zero items is how FormatWriteSession is told not to bother, and
    // it is the honest answer here: the optimisation was never
    // available for this format, it only looked available. Engine's
    // m.db is a rollback-journal database and keeps its scratch copy.
    //
    // For Engine the session plans for no fewer items than the save has
    // changes writing m.db: a cue change asks with hint 0 (it never wants
    // a scratch copy for itself), and asking first it would otherwise
    // make a bulk change later in the same save write the stick's m.db
    // item by item. Every Engine writer of a save goes through this
    // session's writeRoot(), so a scratch copy is safe for all of them.
    // Not export.pdb: changes writing rekordbox include every cue write,
    // which lands in the analysis files and never in export.pdb.
    //
    // Except in a save made of playlist edits alone. Those reach
    // exportLibrary.db only through sharedOneLibraryWriter(), which points
    // its writer at this session's writeRoot() and folds the copy's log
    // before the commit (FormatWriteSession::commit() refuses a copy that
    // is not one file, and takes none while the stick's database has a
    // log). The same flag lets Engine take its copy for any number of
    // them: every playlist edit is its own commit on the stick otherwise.
    const bool playlistsOnly = ctx.playlistEditsOnly(format);
    const int hint = format == "onelibrary"
        ? (playlistsOnly ? std::max(itemCountHint, ctx.changesWriting("onelibrary")) : 0)
        : format == "engine" ? std::max(itemCountHint, ctx.changesWriting("engine"))
                             : itemCountHint;
    const bool anyItemCount = playlistsOnly && (format == "onelibrary" || format == "engine");
    // For the whole save: a failed change is rolled back, and the session
    // still has to commit what the changes before it wrote.
    FormatWriteSession &session = ctx.sharedForWholeSave<FormatWriteSession>(key, [&]() {
        return std::make_unique<FormatWriteSession>(format, catalogPath, hint, label, ctx, anyItemCount,
                                                    closesPerItem);
    });
    // A playlist edit about to go straight into the stick's m.db: its time
    // until noteItemApplied() is what the next save plans with as the
    // per-edit cost (SaveContext::writeMeasurements()).
    if (format == "engine" && session.writesPlaylistEditsDirectly()) {
        ctx.noteEngineEditStarted();
    }
    return session;
}

FormatWriteSession *existingFormatWriteSession(SaveContext &ctx, const std::string &format,
                                               const std::string &catalogPath)
{
    return ctx.sharedForWholeSaveIfPresent<FormatWriteSession>(writeSessionKey(format, catalogPath));
}

namespace
{

// The writer sharedPdbRows() hands out, while it holds rows: none between
// a landing and the next change to ask. Owned with the landing that
// SaveContext keeps, not only by the save's shared resources: what keeps
// a held writer from landing after the save went back is that
// SaveContext::rollBackSave() drops the landing, never a writer that
// happens to be gone.
struct HeldPdbRows
{
    std::shared_ptr<std::optional<infrastructure::rekordbox::PdbRowWriter>> writer =
        std::make_shared<std::optional<infrastructure::rekordbox::PdbRowWriter>>();
};

}  // namespace

infrastructure::engine::EngineTrackFileIndex &sharedEngineTrackFiles(SaveContext &ctx, const FormatWriteSession &session)
{
    return ctx.shared<infrastructure::engine::EngineTrackFileIndex>(
        "engine-track-files:" + application::normalizedPathKey(session.writeRoot()) + "\n"
            + application::normalizedPathKey(session.realRoot()),
        [&]() {
            return std::make_unique<infrastructure::engine::EngineTrackFileIndex>(session.writeRoot(), session.realRoot());
        });
}

std::vector<std::int64_t> djsEnginePlaylistsAtPath(const FormatWriteSession &session, const std::string &path)
{
    namespace engine = infrastructure::engine;
    return engine::withoutTagLists(session.realRoot(), session.writeRoot(),
                                   engine::enginePlaylistIdsAtPath(session.writeRoot(), path), path);
}

std::vector<std::int64_t> djsEnginePlaylistsByTitles(const FormatWriteSession &session,
                                                     const std::vector<std::string> &titles)
{
    namespace engine = infrastructure::engine;
    std::string named;
    for (const std::string &title : titles) {
        named += (named.empty() ? "" : "/") + title;
    }
    return engine::withoutTagLists(session.realRoot(), session.writeRoot(),
                                   engine::enginePlaylistIdsByTitles(session.writeRoot(), titles), named);
}

ChangeOutcome leftForTagLists(SaveContext &ctx, const infrastructure::engine::LeadsToTagLists &why,
                              const std::string &label)
{
    ctx.log().record(label + ": left alone: " + why.what());
    const QString note = QStringLiteral("Not every playlist was brought to Engine: it has a folder of the same name with "
                                        "the My Tags in it. Give the playlist another name in rekordbox, or move your "
                                        "smart playlist out of that folder in Engine DJ, then sync again.");
    if (!ctx.summaryNotes().contains(note)) {
        ctx.addSummaryNote(note);
    }
    return ChangeOutcome::leaveAlone();
}

infrastructure::paths::AskWhoseRow &askWhoseRow(SaveContext &ctx)
{
    auto &ask = ctx.sharedForWholeSave<infrastructure::paths::AskWhoseRow>(
        "whose-row", [] { return std::make_unique<infrastructure::paths::AskWhoseRow>(); });
    ask.unsure = false;
    return ask;
}

void RowOwners::read(const std::vector<domain::Track> &rows)
{
    std::vector<std::string> paths;
    for (const domain::Track &row : rows) {
        if (!row.filePath.empty()) {
            paths.push_back(row.filePath);
        }
    }
    infrastructure::paths::learnTwoTracks(paths, ask);
}

std::optional<bool> RowOwners::isRowOf(const std::string &rowFile, const std::string &file)
{
    const std::optional<bool> told = infrastructure::paths::isRowOfFile(rowFile, file, ask.folders);
    if (told == std::optional<bool>(true) && !infrastructure::paths::spelledAlike(rowFile, file)
        && infrastructure::paths::mayBeAnotherTracks({rowFile}, file, false, ask).front()) {
        return std::nullopt;
    }
    return told;
}

namespace
{
// "rekordbox", "rekordbox and OneLibrary", "rekordbox, OneLibrary and
// Engine DJ".
QString spokenLibraries(const std::set<std::string> &formats)
{
    QStringList names;
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        if (formats.contains(format)) {
            names << QString::fromStdString(domain::catalogDisplayName(format));
        }
    }
    const QString last = names.isEmpty() ? QString() : names.takeLast();
    return names.isEmpty() ? last : names.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last;
}
}  // namespace

QString rowNotToldWhy(const std::set<std::string> &formats)
{
    return QStringLiteral("the stick may have two files of almost the same name, and Seabass cannot tell which of them %1 %2")
        .arg(spokenLibraries(formats), formats.size() > 1 ? QStringLiteral("mean") : QStringLiteral("means"));
}

QString rowNotToldAdvice(const QString &then)
{
    return QStringLiteral("If one of the two files is missing, copy it back to its folder. Otherwise rename or remove one of "
                          "them %1. Then check the stick again, settle what Library Health lists as missing, Save, and %2.")
        .arg(QLatin1String(infrastructure::paths::RenameTwinWhere), then);
}

std::string rowNotToldReason(const std::set<std::string> &formats, const QString &then)
{
    QString both = rowNotToldWhy(formats) + QStringLiteral(". ") + rowNotToldAdvice(then);
    both.chop(1);
    return both.toStdString();
}

void noteRowsNotTold(SaveContext &ctx, const QString &title, const std::set<std::string> &formats)
{
    if (formats.empty()) {
        return;
    }
    const QString note = QStringLiteral("\"%1\" was changed. Another row was left as it was: %2.")
                             .arg(title, rowNotToldWhy(formats));
    if (!ctx.summaryNotes().contains(note)) {
        ctx.addSummaryNote(note);
    }
}

infrastructure::rekordbox::PdbRowWriter &sharedPdbRows(SaveContext &ctx, const FormatWriteSession &session)
{
    const std::string pdb = pathToUtf8(pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb");
    // For the whole save: a rolled-back change fails the save, which never
    // lands what is held, and the rows of the changes before it must not
    // go with the writers rollBackChange() closes.
    bool created = false;
    auto &held = ctx.sharedForWholeSave<HeldPdbRows>("pdb-rows:" + application::normalizedPathKey(pdb), [&]() {
        created = true;
        return std::make_unique<HeldPdbRows>();
    });
    if (created) {
        ctx.onLandHeldWrites([writer = held.writer, pdb]() {
            std::optional<infrastructure::rekordbox::PdbRowWriter> landing;
            landing.swap(*writer);
            if (landing && landing->hasEdits() && !landing->commit()) {
                // The writer says which: the file changed since it was
                // read, the edited copy does not read back, or the write
                // itself failed.
                throw std::runtime_error(landing->commitRefusal() + " (" + pdb + ")");
            }
        });
    }
    if (!*held.writer) {
        held.writer->emplace(pdb);
    }
    return **held.writer;
}

namespace
{

constexpr const char *DeletedNotesKey = "deleted-tracks:noted";
using DeletedNotes = infrastructure::local::DeletedFiles;

}  // namespace

bool noteThatTheyWereDeleted(SaveContext &ctx, const std::filesystem::path &stickRoot,
                             const std::vector<domain::DeletedTrack> &tracks, const std::string &label, std::string *why)
{
    const auto beforeWrite = [&](const std::string &file) { ctx.backupOnceRemovable(file, label); };
    bool replacedDamaged = false;
    if (!infrastructure::local::noteTracksDeleted(stickRoot, tracks, beforeWrite, why, &replacedDamaged)) {
        return false;
    }
    if (replacedDamaged) {
        ctx.log().record(label + ": the stick's note of deleted tracks was damaged, and is begun again");
        ctx.addSummaryNote(QStringLiteral("The stick's note of the tracks you deleted earlier was damaged, so Seabass began a "
                                          "new one. It can't tell those tracks from new ones any more, so the next "
                                          "Sync after rekordbox Export selects no new track by itself: tick the ones "
                                          "you want there."));
    }
    if (auto *notes = ctx.sharedForWholeSaveIfPresent<DeletedNotes>(DeletedNotesKey)) {
        for (const domain::DeletedTrack &track : tracks) {
            notes->add(track.stickRelativePath);
        }
    }
    return true;
}

void forgetThatItWasDeleted(SaveContext &ctx, const std::string &filePath, const std::string &label)
{
    const std::string root = ctx.stickRoot();
    const std::string relative = application::stickRelativePathOf(filePath, root);
    if (relative.empty()) {
        return;
    }
    const std::filesystem::path stickRoot = pathFromUtf8(root);
    const auto &notes = ctx.sharedForWholeSave<DeletedNotes>(DeletedNotesKey, [&] {
        auto noted = std::make_unique<DeletedNotes>();
        for (const domain::DeletedTrack &track : infrastructure::local::deletedTracks(stickRoot)) {
            noted->add(track.stickRelativePath);
        }
        return noted;
    });
    if (!notes.holds(relative)) {
        return;
    }
    std::string why;
    if (!infrastructure::local::forgetTrackDeleted(
            stickRoot, relative, [&](const std::string &file) { ctx.backupOnceRemovable(file, label); }, &why)) {
        ctx.log().record(label + ": still noted as deleted: " + why);
    }
}

}  // namespace seabass::gui
