// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/restore_metadata_change.hpp"

#include <algorithm>
#include <utility>
#include <map>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

#include "application/path_key.hpp"
#include "application/ports/cue_writer.hpp"
#include "domain/junk_cue.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/metadata_row_text.hpp"
#include "gui/onelibrary_cue_writer_adapter.hpp"
#include "gui/unread_cues_text.hpp"
#include "infrastructure/rekordbox/cue_list_check.hpp"
#include "infrastructure/engine/engine_cue_label.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *LogTag = "metadata-restore";

// The cues for an Engine row, on rekordbox's timeline.
std::vector<domain::CuePoint> cuesForEngine(const domain::MetadataRestoreProposal &proposal, const std::string &sourceId)
{
    return domain::withNamesAndColoursNow(proposal.cuesFor("engine", sourceId), proposal.cuesNowOn("engine", sourceId), proposal.cuesToleranceMs);
}

// The proposal's cues at Engine's own positions (#50), put back with
// writeEngineStoredCues(). Cues the store took in from Engine carry the
// shift the Engine reader had added then (0 for ones stored before the
// store recorded it); the Engine position is theirs minus that.
std::vector<domain::CuePoint> cuesAsEngineStored(const domain::MetadataRestoreProposal &proposal, const std::string &sourceId)
{
    std::vector<domain::CuePoint> cues = cuesForEngine(proposal, sourceId);
    infrastructure::engine::shiftCuePositions(cues, -proposal.cuesEngineShiftMs.value_or(0.0));
    return cues;
}

// And for a rekordbox catalog.
std::vector<domain::CuePoint> cuesForPioneer(const domain::MetadataRestoreProposal &proposal, const std::string &format,
                                             const std::string &sourceId)
{
    // The backup's go to rekordbox's timeline; the ones there now are on it.
    domain::MetadataRestoreProposal there = proposal;
    for (auto *list : {&there.cues, &there.engineCues}) {
        *list = infrastructure::engine::backedUpCuesForRekordbox(std::move(*list), proposal.cuesEngineShiftMs, proposal.stickTrack);
    }
    there.cuesEngineShiftMs.reset();
    auto cues = there.cuesFor(format, sourceId);
    for (domain::CuePoint &cue : cues) {
        if (infrastructure::engine::isEngineDefaultLabel(cue)) {
            cue.comment.clear();
        }
    }
    return domain::withNamesAndColoursNow(std::move(cues), proposal.cuesNowOn(format, sourceId), proposal.cuesToleranceMs);
}

// One format's writer for a whole save: the format's cue writer plus,
// for rekordbox, the best-effort OneLibrary mirror. Created by the first
// change that needs it and shared by the rest (SaveContext::shared), so
// a restore of four hundred tracks opens each database once rather than
// four hundred times.
struct RestoreWriterContext
{
    // The hint comes from the controller, which knows how many tracks
    // it is staging. It matters: at a hint of 1 the session never earns
    // a scratch copy, and every rated track then pays a whole-file
    // durable rewrite of export.pdb onto the stick -- 400 of them on a
    // full restore, against one at the end with a copy.
    //
    // The session matters even when it decides against a scratch copy,
    // because it is shared: it is how this change and every other change
    // writing the same database in the same save agree on ONE file to
    // write and one commit. Writing the real database directly while
    // another change has it redirected to a scratch copy loses whatever
    // this wrote, the moment that copy is committed back -- and the page
    // reports the restore as applied.
    RestoreWriterContext(const QString &format, const QString &path, SaveContext &ctx, int itemCountHint)
        // Hint 0 for OneLibrary: this feature writes that format's
        // database directly, so it must never be the change that talks
        // the session into a scratch copy nobody's writes would reach.
        : session(sharedFormatWriteSession(ctx, format.toStdString(), path.toStdString(),
                                            format == "onelibrary" ? 0 : itemCountHint, LogTag))
    {
        // The real catalog folder. rekordbox needs it even when the
        // session redirects: cues live in per-track ANLZ files next to
        // the audio, not in export.pdb, so the scratch copy -- which
        // holds the database and nothing else -- is not where they go.
        // Same split makeContext() draws in Clean Up.
        const std::string realRoot = path.toStdString();
        // The database, wherever the session decided it should be
        // written. Nothing here backs it up: the session did that before
        // handing the root out, and it is the thing that commits it.
        const std::string dbRoot = session.writeRoot();

        if (format == "rekordbox") {
            auto files = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(realRoot, sharedAnlzPathIndex(ctx, path));
            files->setNamesNewCues(true);
            writer = std::move(files);
            // The two rekordbox formats are one library, so a cue
            // written to one and not the other leaves them disagreeing.
            // A database that is THERE and will not open is allowed to
            // throw: the save loop turns it into a failed change and
            // puts back what it had written. It used to be logged and
            // left as a null mirror, so every mirror write below was
            // skipped and the change reported success having written
            // only half the library. Absent is still absent -- that is
            // what existsFor() decides.
            if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(realRoot)) {
                {
                    // The real PIONEER root, like every other mirror
                    // call site, and NOT this database's write session --
                    // which was tried, and loses the write.
                    //
                    // exportLibrary.db runs in WAL mode. While a writer
                    // connection is open, its committed rows live in
                    // exportLibrary.db-wal, and FormatWriteSession
                    // commits by copying the single .db file back. The
                    // save holds its writers open across that copy, so
                    // anything written through a scratch copy is left
                    // behind in a -wal file nobody copies. Measured, not
                    // reasoned: PRAGMA journal_mode returns "wal" on the
                    // committed fixture, and a write through a scratching
                    // session reads back empty afterwards.
                    //
                    // So the scratch path is the unsafe one for this
                    // format, whichever way round the sharing argument
                    // goes. See docs/metadata-backup-plan.md.
                    mirror = &sharedOneLibraryWriter(ctx, realRoot,
                                                      pathToUtf8(pathFromUtf8(realRoot).parent_path()));
                    oneLibrary = mirror;
                }
            }
        } else if (format == "engine") {
            auto engineWriter = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(dbRoot);
            // dbRoot may be a scratch copy, which holds the database, not
            // the audio.
            engineWriter->setAudioRoot(realRoot);
            useSaveLeadIns(ctx, *engineWriter, realRoot);
            writer = std::move(engineWriter);
        } else {
            // OneLibrary writes are asked for on the REAL root, never on
            // a scratch copy of this change's own, for the WAL reason
            // spelled out on the mirror above: a scratch copy commits the
            // .db file alone and leaves the rows behind in the -wal file.
            // Engine's m.db is a rollback-journal database and has no such
            // problem, which is why only this branch differs. A save of
            // playlist edits that opened the writer on its own copy
            // before this change hands that one out instead
            // (sharedOneLibraryWriter()), and the copy it commits holds
            // what this change wrote.
            //
            // Empty map: each change registers its own track through
            // notePath() as it applies, so one adapter serves the save,
            // and it writes through the save's shared writer so two
            // features cannot open two instances against one file.
            auto adapter = std::make_unique<OneLibraryCueWriterAdapter>(
                realRoot, std::unordered_map<std::string, std::string>{},
                pathToUtf8(pathFromUtf8(realRoot).parent_path()));
            oneLibrary = &sharedOneLibraryWriter(ctx, realRoot, pathToUtf8(pathFromUtf8(realRoot).parent_path()));
            adapter->useSharedWriter(*oneLibrary);
            writer = std::move(adapter);
        }
    }

    FormatWriteSession &session;
    std::unique_ptr<application::CueWriter> writer;
    // Owned by the save (SaveContext::shared), not by this context.
    infrastructure::onelibrary::OneLibraryCueWriter *mirror = nullptr;
    // The mirror, or the writer of a track only OneLibrary lists.
    infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
};

// Writes the rating and the comment, per format, and says in the log
// what each format could not take rather than leaving a gap.
//
// The per-format table is measured, not assumed -- see
// docs/metadata-backup-plan.md and tests/pdb_rating_write_test.cpp:
// Engine and OneLibrary take both fields; export.pdb takes the rating
// (one byte, already there) and cannot take a comment it does not
// already have room for.
// What one track's annotation write did. `ok` false means a write was
// attempted and is known NOT to have reached the catalog, so the change
// must report a failure rather than let the page take the track off its
// list. `wroteToWriteRoot` says whether anything actually went into the
// SESSION's write root -- which is what decides whether a cancelled save
// may throw its scratch copy away. A write to some other database (the
// OneLibrary mirror, which never goes through this format's session)
// does not count towards it.
struct AnnotationOutcome
{
    bool ok = true;
    bool wroteToWriteRoot = false;
    // Which half could not take it. The caller used to say "could not be
    // written into export.pdb" whatever had failed, which was the wrong
    // room as soon as the mirror could fail the change too.
    QString error;
    // #440: OneLibrary's rating was not as the page read it (Changed,
    // RowsChanged), or could not be read (Unreadable): nothing was
    // written, export.pdb included. `ratingFound`: OneLibrary's rows of
    // the track as the save read them.
    std::optional<infrastructure::onelibrary::OneLibraryCueWriter::RatingSinceRead> ratingLeftAlone;
    infrastructure::onelibrary::OneLibraryRatingsAsRead ratingFound;
    // #368: the genre went into Engine; or Engine's genre was not the one
    // the page read, and was left as it is.
    bool genreWritten = false;
    bool genreLeftAlone = false;
    // The page could not read Engine's genre: never written over.
    bool genreUnread = false;
    // The genre write or its read threw: not written, why.
    std::string genreFailed;
};

// `ratingAsRead`, when given (#440), is OneLibrary's rating of the track as
// the page read it, nullopt when it could not be read.
AnnotationOutcome applyAnnotation(SaveContext &ctx, RestoreWriterContext &writer, const QString &format, const QString &path,
                      const std::string &sourceId, const domain::MetadataRestoreProposal &proposal,
                      const std::optional<infrastructure::onelibrary::OneLibraryRatingsAsRead> *ratingAsRead)
{
    const std::optional<int> stars = proposal.ratingOffered ? proposal.rating : std::nullopt;
    const std::optional<std::string> comment =
        proposal.commentOffered ? std::optional<std::string>(proposal.comment) : std::nullopt;
    const bool genre = proposal.genreOffered && format == "engine";
    if (!stars && !comment && !genre) {
        return {};
    }
    // Engine's genre as the page read it: the row's own on the Restore
    // page, where the track's folded genre can be rekordbox's; Sync's
    // proposal is Engine's track itself, without rows.
    const std::string *genreAsRead = &proposal.stickTrack.genre;
    for (const auto &row : proposal.stickTrack.catalogRows) {
        if (row.format == "engine" && row.sourceId == sourceId) {
            genreAsRead = &row.genre;
        }
    }

    if (format == "engine") {
        auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(writer.writer.get());
        if (!engine) {
            ctx.log().record(std::string(LogTag) + ": no Engine writer for \"" + proposal.stickTrack.title +
                             "\"; its rating and comment were not written");
            return {};
        }
        AnnotationOutcome outcome;
        if (genre) {
            // #368: only over the genre the page read, so a genre set on the
            // player since is never written over. Read and written in this
            // save's copy of m.db; a throw leaves it unwritten, logged.
            try {
                const std::optional<std::string> now = engine->storedGenre(sourceId);
                if (proposal.stickTrack.genreUnread) {
                    outcome.genreUnread = true;
                    ctx.log().record(std::string(LogTag) + ": left the genre of \"" + proposal.stickTrack.title
                                     + "\" alone: the page could not read it");
                } else if (!now || *now != *genreAsRead) {
                    outcome.genreLeftAlone = true;
                    ctx.log().record(std::string(LogTag) + ": left the genre of \"" + proposal.stickTrack.title
                                     + "\" alone: Engine's is not the one the page read");
                } else {
                    engine->writeGenre(sourceId, proposal.genre);
                    outcome.genreWritten = true;
                    outcome.wroteToWriteRoot = true;
                }
            } catch (const std::exception &e) {
                outcome.genreWritten = false;
                outcome.genreFailed = e.what();
                ctx.log().record(std::string(LogTag) + ": Engine genre write failed for \""
                                 + proposal.stickTrack.title + "\": " + e.what());
            }
        }
        if (!stars && !comment) {
            return outcome;
        }
        // writeAnnotation throws when the track has gone from the
        // database since the scan. The cues for this track are already
        // written by now, so failing the whole save over a rating would
        // undo more than it saves: log it and let the rest through, the
        // way the OneLibrary paths below do.
        // Reported as written only on the path that actually wrote. A
        // save whose every Engine write threw has put nothing into the
        // scratch copy, and saying otherwise would have a cancel commit
        // that untouched copy back over the stick -- reverting whatever
        // another change wrote to the real m.db.
        try {
            engine->writeAnnotation(sourceId, stars, comment);
            outcome.wroteToWriteRoot = true;
        } catch (const std::exception &e) {
            ctx.log().record(std::string(LogTag) + ": Engine annotation write failed for \"" +
                             proposal.stickTrack.title + "\": " + e.what());
        }
        return outcome;
    }

    if (format == "rekordbox") {
        AnnotationOutcome outcome;
        // #440: a rating the page read from export.pdb alone, OneLibrary's
        // read with it. OneLibrary's is read again and written in one
        // transaction, before export.pdb: as read, both take the rating;
        // otherwise neither does, so the two halves of the library are not
        // split over a rating the page never saw. `mirrorRatingDone`:
        // OneLibrary's half done here, written or with no row to write.
        bool mirrorRatingDone = false;
        using RatingSinceRead = infrastructure::onelibrary::OneLibraryCueWriter::RatingSinceRead;
        if (stars && ratingAsRead && writer.mirror && !proposal.stickTrack.filePath.empty()) {
            RatingSinceRead since = RatingSinceRead::Unreadable;
            try {
                if (*ratingAsRead) {
                    since = writer.mirror->writeRatingForPathIfAsRead(proposal.stickTrack.filePath, *stars,
                                                                      **ratingAsRead, &outcome.ratingFound);
                }
            } catch (const std::exception &e) {
                // The write itself failed: as for the mirror below.
                ctx.log().record(std::string(LogTag) + ": OneLibrary rating write failed: " + e.what());
                outcome.ok = false;
                outcome.error = QStringLiteral("Could not write the rating into OneLibrary for \"%1\": "
                                               "%2. The save stops here and puts back what it wrote. Check that "
                                               "the stick is connected and not write protected, then save again.")
                                    .arg(QString::fromStdString(proposal.stickTrack.title), QString::fromUtf8(e.what()));
                return outcome;
            }
            switch (since) {
            case RatingSinceRead::Written:
                ctx.log().record(std::string(LogTag) + ": OneLibrary rating written as read for \""
                                 + proposal.stickTrack.title + "\"");
                mirrorRatingDone = true;
                break;
            case RatingSinceRead::NotListed:
                ctx.log().record(std::string(LogTag) + ": OneLibrary does not list this file; nothing to mirror");
                mirrorRatingDone = true;
                break;
            case RatingSinceRead::RowsChanged:
            case RatingSinceRead::Changed:
            case RatingSinceRead::Unreadable:
                outcome.ratingLeftAlone = since;
                return outcome;
            }
        }
        // The rating is a one-byte field in export.pdb, which no cue
        // write touches, so it needs a writer of its own.
        //
        // Written and committed here rather than buffered across the
        // save. PdbRowWriter reads the whole file at construction and
        // commit() refuses if anything changed underneath, so holding
        // one open across a save that another change also writes
        // export.pdb into guarantees one of them loses.
        if (stars) {
          try {
            // The session's root, not the stick's: when another change
            // has this database redirected to a scratch copy, that copy
            // is the one that will be committed back.
            const std::string pdbPath =
                pathToUtf8(pathFromUtf8(writer.session.writeRoot()) / "rekordbox" / "export.pdb");
            infrastructure::rekordbox::PdbRowWriter rows(pdbPath);
            if (!rows.setTrackRating(static_cast<uint32_t>(std::stoul(sourceId)), *stars)) {
                // The row this proposal was built from is not in the
                // catalog any more. Nothing to write and nothing broken,
                // so the save carries on and the log says why.
                ctx.log().record(std::string(LogTag) + ": no DeviceLibrary row with id=" + sourceId +
                                 " (\"" + proposal.stickTrack.title + "\"); its rating was not written");
            } else if (!rows.commit()) {
                ctx.log().record(std::string(LogTag) + ": FAILED to write the restored rating into " + pdbPath +
                                 " for \"" + proposal.stickTrack.title + "\": " + rows.commitRefusal());
                outcome.ok = false;
                outcome.error = QString::fromStdString(
                    rows.notWrittenText("the restored rating of \"" + proposal.stickTrack.title + "\""));
            } else {
                // Into the session's write root -- the scratch copy of
                // export.pdb when this save has one. It has to be
                // counted for exactly the reason the Engine path is:
                // FormatWriteSession discards a scratch nothing was
                // applied to, so an uncounted rating is a rating a
                // cancelled or failed save throws away after the page
                // has already been told it landed.
                outcome.wroteToWriteRoot = true;
            }
          } catch (const std::exception &e) {
            // A missing, truncated or unparseable export.pdb, or a
            // rating out of range. The rating did not reach the catalog
            // either way, so this reports a failed save for the same
            // reason the commit() branch above does: success here would
            // take the track off the page's list with the old rating
            // still on the stick. Same room, other door.
            ctx.log().record(std::string(LogTag) + ": DeviceLibrary rating write failed for \"" +
                             proposal.stickTrack.title + "\": " + e.what());
            outcome.ok = false;
            outcome.error = QStringLiteral("The restored rating could not be written into export.pdb for \"%1\": %2")
                                .arg(QString::fromStdString(proposal.stickTrack.title), QString::fromUtf8(e.what()));
          }
        }
        // The mirror is the other half of the same library, and it is
        // the half that can take a comment of any length. Attempted even
        // when export.pdb refused: a separate database, the only half
        // that takes a comment at all, and giving up a write that had
        // nothing wrong with it helps nobody.
        bool mirrorTookIt = false;
        const std::optional<int> mirrorStars = mirrorRatingDone ? std::nullopt : stars;
        if (writer.mirror && !proposal.stickTrack.filePath.empty() && (mirrorStars || comment)) {
            try {
                if (!writer.mirror->hasTrackAtPath(proposal.stickTrack.filePath)) {
                    // Not listed there at all, so there is no second copy
                    // of this track to disagree with. Asked rather than
                    // inferred from the exception.
                    ctx.log().record(std::string(LogTag) + ": OneLibrary does not list this file; nothing to mirror");
                } else {
                    writer.mirror->writeAnnotationForPath(proposal.stickTrack.filePath, mirrorStars, comment);
                    mirrorTookIt = true;
                    // Deliberately NOT counted: this is exportLibrary.db,
                    // a different database from the one this session holds.
                }
            } catch (const std::exception &e) {
                // Was logged and carried on, so a rating that reached
                // export.pdb and not Device Library Plus left the two
                // halves disagreeing while the page said the restore had
                // landed.
                ctx.log().record(std::string(LogTag) + ": OneLibrary annotation write failed: " + e.what());
                outcome.ok = false;
                outcome.error = QStringLiteral("Could not write the restored rating into Device Library Plus "
                                               "for \"%1\": %2. The save stops here and puts back what this "
                                               "change wrote, so DeviceLibrary and Device Library Plus stay "
                                               "in agreement.")
                                    .arg(QString::fromStdString(proposal.stickTrack.title),
                                         QString::fromUtf8(e.what()));
            }
        }
        if (comment && !mirrorTookIt) {
            // Measured: export.pdb keeps a comment in a byte span fixed
            // at export time, and 1160 of the fixture's 1161 tracks have
            // a span of zero. Writing a truncated prefix of the DJ's own
            // sentence would be worse than not writing it, so this says
            // so instead. The page says the same thing before the save.
            //
            // Only when the mirror did not take it: on a stick carrying
            // both catalogs the comment did go back, and saying it could
            // not would contradict both the page and the truth.
            ctx.log().record(std::string(LogTag) + ": DeviceLibrary cannot store a comment for \"" +
                             proposal.stickTrack.title + "\": its row has no room to grow one");
        }
        return outcome;
    }

    // format == "onelibrary": the adapter is this format's cue writer,
    // and it holds the one OneLibrary connection this save opens. Going
    // through it rather than constructing a second writer is what keeps
    // the whole save at one key derivation instead of one per track.
    auto *adapter = dynamic_cast<OneLibraryCueWriterAdapter *>(writer.writer.get());
    if (!adapter) {
        ctx.log().record(std::string(LogTag) + ": no OneLibrary writer for \"" + proposal.stickTrack.title +
                         "\"; its rating and comment were not written");
        return {};
    }
    try {
        adapter->writer().writeAnnotationForPath(proposal.stickTrack.filePath, stars, comment);
        return {.ok = true, .wroteToWriteRoot = true};
    } catch (const std::exception &e) {
        ctx.log().record(std::string(LogTag) + ": OneLibrary annotation write failed: " + e.what());
    }
    return {};
}

// The tracks whose cues had no analysis file to go into, by change id.
struct WithoutCueFile
{
    struct Track
    {
        QString title;
        bool damaged = false;
    };
    std::map<QString, Track> tracks;
};

// Said once the save has committed: one sentence for the files that are
// not there and one for the damaged ones, however many.
void noteWithoutCueFile(SaveContext &ctx, const QString &id, const QString &title, bool damaged)
{
    static const std::string key = "metadata-restore:without-cue-file";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<WithoutCueFile>(key, [&]() {
        created = true;
        return std::make_unique<WithoutCueFile>();
    });
    notes.tracks[id] = {title, damaged};
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
        const auto *notes = ctx.sharedForWholeSaveIfPresent<WithoutCueFile>(key);
        if (!notes) {
            return;
        }
        for (const bool damaged : {false, true}) {
            QStringList titles;
            for (const auto &[id, track] : notes->tracks) {
                if (track.damaged == damaged && after.appliedIds.contains(id)) {
                    titles << track.title;
                }
            }
            if (!titles.isEmpty()) {
                ctx.addSummaryNote(
                    QStringLiteral("%1 left alone in DeviceLibrary and OneLibrary: the analysis file that holds the "
                                   "cues is %2.")
                        .arg(titles.size() == 1 ? QStringLiteral("1 track was")
                                                : QStringLiteral("%1 tracks were").arg(titles.size()),
                             damaged ? QStringLiteral("damaged (%1)").arg(namedTracks(titles))
                                     : QStringLiteral("not on the stick")));
            }
        }
    });
}

}  // namespace

RestoreMetadataChange::RestoreMetadataChange(QString format, QString path, QString sourceId,
                                              domain::MetadataRestoreProposal proposal, int itemCountHint)
    : m_format(std::move(format)), m_path(std::move(path)), m_sourceId(std::move(sourceId)),
      m_proposal(std::move(proposal)), m_itemCountHint(itemCountHint)
{
}

QString RestoreMetadataChange::id() const
{
    return "metadata-restore:" + m_format + ":" + m_sourceId;
}

QStringList RestoreMetadataChange::unitKeys() const
{
    if (m_proposal.stickTrack.filePath.empty()) {
        return {id()};
    }
    return {"metadata-restore:"
            + QString::fromStdString(application::normalizedPathKey(m_proposal.stickTrack.filePath))};
}

QString RestoreMetadataChange::description() const
{
    const QString title = QString::fromStdString(m_proposal.stickTrack.title.empty()
                                                      ? m_proposal.stickTrack.filename
                                                      : m_proposal.stickTrack.title);
    const int cues = static_cast<int>(m_proposal.cuesFor(m_format.toStdString(), m_sourceId.toStdString()).size());
    // A proposal can be staged for its rating or its comment alone --
    // the cues may conflict and be skipped, or there may be none stored.
    // Saying "Put 0 stored cue(s) back" would describe a write this
    // change no longer makes.
    if (!m_proposal.cuesOffered) {
        QStringList fields;
        if (m_proposal.ratingOffered) {
            fields << QStringLiteral("rating");
        }
        if (m_proposal.commentOffered) {
            fields << QStringLiteral("comment");
        }
        if (m_proposal.genreOffered && m_format == "engine") {
            fields << QStringLiteral("genre");
        }
        return QStringLiteral("Put the stored %1 back on \"%2\"").arg(metadataSpokenList(fields), title);
    }
    if (m_proposal.cuesFillAGap) {
        const QString text = QStringLiteral("Put %1 stored cue(s) back on \"%2\"").arg(cues).arg(title);
        const int replaced = m_proposal.startCuesReplaced();
        return replaced == 0 ? text : text + QStringLiteral(", over %1 in its first second").arg(replaced);
    }
    return QStringLiteral("Replace the cues on \"%1\" with the %2 stored one(s)").arg(title).arg(cues);
}

QString RestoreMetadataChange::verb() const
{
    return QStringLiteral("restored");
}

QString RestoreMetadataChange::unit() const
{
    return QStringLiteral("tracks");
}

QStringList RestoreMetadataChange::formatsTouched() const
{
    return {m_format};
}

// The format decides which catalog is written; rekordbox additionally
// writes this track's own analysis file, whose path needs the shared
// index apply() would build anyway. Same shape as MergeCuesChange.
//
// Both flags follow what this particular proposal will actually write,
// because WriteScope is declared in both directions: a proposal staged
// for its rating alone writes no analysis file, and one that restores a
// rating does rewrite export.pdb -- which the up-front backup has to
// cover rather than leaving to applyAnnotation's backupOnce mid-loop.
std::vector<BackupTarget> RestoreMetadataChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    const domain::TrackId track{m_format.toStdString(), m_sourceId.toStdString()};
    const WriteScope scope{.cueData = m_proposal.cuesOffered,
                           .catalogRows = m_proposal.ratingOffered,
                           .oneLibraryMirror = true};
    for (const auto &file : filesWrittenFor(scope, track, m_path, ctx)) {
        targets.push_back({file, LogTag});
    }
    if (m_proposal.cuesOffered) {
        domain::Track row = m_proposal.stickTrack;
        row.format = m_format.toStdString();
        row.sourceId = m_sourceId.toStdString();
        if (auto origins = cueOriginsBackupTarget(m_path.toStdString(), row, LogTag)) {
            targets.push_back(*origins);
        }
    }
    return targets;
}

// What apply() writes for this proposal: the cues only when offered (an
// empty set offered is a set written), the rating only when offered and
// set, exactly as applyAnnotation() decides it.
std::vector<RekordboxWrite> RestoreMetadataChange::rekordboxWrites() const
{
    if ((m_format != "rekordbox" && m_format != "onelibrary") || m_proposal.stickTrack.filePath.empty()) {
        return {};
    }
    RekordboxWrite write;
    write.filePath = m_proposal.stickTrack.filePath;
    if (m_proposal.cuesOffered) {
        write.cues = m_cuesWritten
            ? *m_cuesWritten
            : domain::writtenOverStartCues(m_proposal.cuesNowOn(m_format.toStdString(), m_sourceId.toStdString()),
                                           cuesForPioneer(m_proposal, m_format.toStdString(), m_sourceId.toStdString()), false);
    }
    if (m_proposal.ratingOffered && m_proposal.rating) {
        write.rating = *m_proposal.rating;
    }
    if (!write.cues && !write.rating) {
        return {};
    }
    return {std::move(write)};
}

std::vector<std::string> RestoreMetadataChange::genresWritten() const
{
    if (!m_genreWritten || m_proposal.stickTrack.filePath.empty()) {
        return {};
    }
    return {m_proposal.stickTrack.filePath};
}

// Every cue writer replaces the track's whole set, and the set this one
// writes keeps the cues the track had when the page read it, not ones a
// player set on it since: read again before the save writes anything, so
// this save's own writes are never taken for such a change.
namespace
{
// The annotation fields applyAnnotation() writes for this proposal.
AnnotationFields annotationWritten(const domain::MetadataRestoreProposal &proposal)
{
    return {.rating = proposal.ratingOffered && proposal.rating.has_value(), .comment = proposal.commentOffered};
}
}  // namespace

void RestoreMetadataChange::beforeSave(SaveContext &ctx)
{
    m_sinceStaged = SinceStaged::Same;
    m_annotationSinceStaged = SinceStaged::Same;
    m_annotationChanged = {};
    // Set by apply() alone, which may not get that far this time (#440).
    m_ratingLeftAlone = false;
    domain::Track row = m_proposal.stickTrack;
    row.format = m_format.toStdString();
    row.sourceId = m_sourceId.toStdString();
    if (m_proposal.cuesOffered) {
        // A file gone since is this change's own case, damaged or not: it
        // brings the analysis files back first where they are chosen, and
        // otherwise leaves the track out and says the file is not on the
        // stick.
        m_sinceStaged = cuesSinceStaged(ctx, m_path.toStdString(), row, /*fileGoneIsOwnCase=*/true);
        if (m_sinceStaged == SinceStaged::FileGone) {
            m_sinceStaged = SinceStaged::Same;
        }
    }
    if (m_sinceStaged == SinceStaged::Same) {
        m_annotationSinceStaged =
            annotationSinceStaged(ctx, m_path.toStdString(), row, annotationWritten(m_proposal), &m_annotationChanged);
    }
}

void RestoreMetadataChange::setOneLibraryRatingAsRead(
    std::optional<infrastructure::onelibrary::OneLibraryRatingsAsRead> asRead,
    infrastructure::onelibrary::OneLibraryRatingNever never)
{
    m_checkOneLibraryRating = true;
    m_oneLibraryRatingAsRead = std::move(asRead);
    m_oneLibraryRatingNever = never;
}

namespace
{
// A rating in words, as the page's rows say it: "2 stars", "no rating".
QString starsWords(const std::optional<int64_t> &stars)
{
    if (!stars) {
        return QStringLiteral("no rating");
    }
    return *stars == 1 ? QStringLiteral("1 star") : QStringLiteral("%1 stars").arg(*stars);
}

// The note for a rating left alone (#440), naming the library and, where
// its rows hold one, OneLibrary's rating now: more than #424's
// changedSinceStagedNote() (staged_track_check.hpp) can say. "Its rating changed" only when it did: other
// rows listing the track, or a rating that cannot be read, say that.
QString ratingSinceReadNote(const std::string &title,
                            infrastructure::onelibrary::OneLibraryCueWriter::RatingSinceRead since,
                            const infrastructure::onelibrary::OneLibraryRatingsAsRead &asRead,
                            const infrastructure::onelibrary::OneLibraryRatingsAsRead &found,
                            infrastructure::onelibrary::OneLibraryRatingNever never)
{
    using RatingSinceRead = infrastructure::onelibrary::OneLibraryCueWriter::RatingSinceRead;
    using Never = infrastructure::onelibrary::OneLibraryRatingNever;
    const QString name = QString::fromStdString(title);
    const QString again = QStringLiteral(" Look at it again on this page and choose anew.");
    const QString exportAgain =
        QStringLiteral(" To change it, set the rating in rekordbox and export to this stick again.");
    // A rating the page could never read, said as the page's row says it:
    // choosing anew cannot help.
    if (since == RatingSinceRead::Unreadable && never == Never::NoRatingColumn) {
        return QStringLiteral("%1 was left alone: OneLibrary on this stick keeps no ratings.").arg(name) + exportAgain;
    }
    if (since == RatingSinceRead::Unreadable && never == Never::TwoSpellings) {
        return QStringLiteral("%1 was left alone: OneLibrary lists it under two other spellings of its file name, so "
                              "Seabass cannot tell which rating is its.")
                   .arg(name)
            + exportAgain;
    }
    // Unreadable already when the page read it: choosing anew cannot help.
    if (since == RatingSinceRead::Unreadable
        && std::any_of(asRead.begin(), asRead.end(), [](const auto &r) { return !r.readable; })) {
        return QStringLiteral("%1 was left alone: OneLibrary holds a rating for it that Seabass cannot read. To "
                              "change it, set the rating in rekordbox and export to this stick again.")
            .arg(name);
    }
    if (since == RatingSinceRead::Unreadable) {
        return QStringLiteral("%1 was left alone: its rating in OneLibrary could not be read again at Save, so "
                              "Seabass cannot tell what changed on the stick.")
                   .arg(name)
            + again;
    }
    if (since == RatingSinceRead::RowsChanged && found.empty()) {
        return QStringLiteral("%1 was left alone: OneLibrary no longer lists it, and did when you chose this.")
                   .arg(name)
            + again;
    }
    if (since == RatingSinceRead::RowsChanged && asRead.empty()) {
        return QStringLiteral("%1 was left alone: OneLibrary lists it now, and did not when you chose this.")
                   .arg(name)
            + again;
    }
    if (since == RatingSinceRead::RowsChanged) {
        return QStringLiteral("%1 was left alone: OneLibrary lists it in other rows than when you chose this, so "
                              "Seabass cannot tell whether its rating there changed.")
                   .arg(name)
            + again;
    }
    std::optional<int64_t> now;
    if (oneRatingOf(found, &now)) {
        return QStringLiteral("%1 was left alone: its rating in OneLibrary changed on the stick after you chose "
                              "this, and OneLibrary now has %2.")
                   .arg(name, starsWords(now))
            + again;
    }
    return QStringLiteral("%1 was left alone: its rating in OneLibrary changed on the stick after you chose this.")
               .arg(name)
        + again;
}
}  // namespace

ChangeOutcome RestoreMetadataChange::apply(SaveContext &ctx)
{
    const domain::Track &track = m_proposal.stickTrack;
    const std::string sourceId = m_sourceId.toStdString();

    // The track's cues changed on the stick since the page read them
    // (#424): the whole restore of this track in this catalog is left
    // alone, its rating and comment with it, and the track named.
    if (m_sinceStaged != SinceStaged::Same) {
        domain::Track row = track;
        row.format = m_format.toStdString();
        row.sourceId = sourceId;
        noteChangedSinceStaged(ctx, row, m_sinceStaged, QStringLiteral("cues"), LogTag,
                               QStringLiteral("Nothing else of it was restored there."));
        return ChangeOutcome::leaveAlone(leftAloneReason(m_sinceStaged));
    }
    // Its rating or comment changed there since (#424): the same.
    if (m_annotationSinceStaged != SinceStaged::Same) {
        domain::Track row = track;
        row.format = m_format.toStdString();
        row.sourceId = sourceId;
        // The field that changed, when it is known; all it writes otherwise.
        const AnnotationFields named = m_annotationSinceStaged == SinceStaged::Changed
                && (m_annotationChanged.rating || m_annotationChanged.comment)
            ? m_annotationChanged
            : annotationWritten(m_proposal);
        noteChangedSinceStaged(ctx, row, m_annotationSinceStaged, annotationFieldsText(named),
                               LogTag);
        return ChangeOutcome::leaveAlone(leftAloneReason(m_annotationSinceStaged));
    }

    // One writer per format for the whole save, not one per track. The
    // key deliberately does not carry the sourceId: the OneLibrary
    // adapter learns this track's path through notePath() below, so
    // every track in the save shares one adapter and therefore one
    // SQLCipher connection and one key derivation. Keying it per track
    // cost two opens per track, ~115 ms of PBKDF2 each -- see
    // tests/restore_metadata_change_test.cpp case 6, which counts them.
    const std::string key = "metadata-restore:" + m_format.toStdString();

    // rekordbox's cues go into the track's .EXT. The page offers none where
    // it is gone; one that went since, or an analysis this save did not put
    // back, leaves the rekordbox half of this track alone, and only that.
    if (m_proposal.cuesOffered && m_format != "engine") {
        const std::string root = m_path.toStdString();
        std::optional<std::string> analyzePath;
        bool known = true;
        if (m_format == "rekordbox") {
            const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
            const auto trackId = static_cast<uint32_t>(std::stoul(sourceId));
            analyzePath = pathIndex ? pathIndex->pathFor(trackId)
                                    : infrastructure::rekordbox::findAnlzPathForTrackId(root, trackId);
        } else {
            known = false;
            for (const auto &row : track.catalogRows) {
                if (row.format == "onelibrary" && row.sourceId == sourceId && !row.analysisFile.empty()) {
                    known = true;
                    analyzePath = row.analysisFile;
                }
            }
        }
        if (known
            && (!analyzePath
                || !infrastructure::rekordbox::canWriteCueFiles(root, *analyzePath))) {
            std::error_code ec;
            const bool damaged = analyzePath
                && std::filesystem::file_size(pathFromUtf8(infrastructure::rekordbox::extAnlzPath(root, *analyzePath)), ec) > 0
                && !ec;
            ctx.log().record(std::string(LogTag) + ": " + m_format.toStdString() + " track id=" + sourceId + " (\"" +
                             track.title + "\") left alone: its analysis file for cues is " +
                             (damaged ? "damaged" : "not on the stick"));
            noteWithoutCueFile(ctx, id(), QString::fromStdString(track.title.empty() ? track.filename : track.title),
                               damaged);
            return ChangeOutcome::leaveAlone();
        }
    }
    RestoreWriterContext &writer = ctx.shared<RestoreWriterContext>(
        key, [&]() { return std::make_unique<RestoreWriterContext>(m_format, m_path, ctx, m_itemCountHint); });
    if (auto *adapter = dynamic_cast<OneLibraryCueWriterAdapter *>(writer.writer.get())) {
        adapter->notePath(sourceId, track.filePath);
    }

    if (m_format == "rekordbox" && m_proposal.cuesOffered) {
        // rekordbox keeps cues per track, in ANLZ files, so the file to
        // back up is this track's own. Nothing to back up when no cue
        // write is coming: the rating goes into export.pdb, which
        // applyAnnotation backs up itself.
        const std::string root = m_path.toStdString();
        const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
        const auto trackId = static_cast<uint32_t>(std::stoul(sourceId));
        auto analyzePath = pathIndex ? pathIndex->pathFor(trackId)
                                     : infrastructure::rekordbox::findAnlzPathForTrackId(root, trackId);
        if (analyzePath) {
            for (const auto &file : infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath)) {
                ctx.backupOnce(file, LogTag);
            }
        }
    }

    // Only when the plan actually offers cues. Every writer treats the
    // vector it is handed as the complete set for the track, so writing
    // an empty one does not mean "leave the cues alone" -- it means
    // "delete them". A proposal staged for its rating alone carries no
    // cues, and under the skip-all default a track whose cues conflict
    // carries none either: exactly the DJ's live work that the default
    // exists to protect.
    bool wroteIntoWriteRoot = false;
    if (m_proposal.cuesOffered) {
        if (m_format == "engine") {
            // The backup's cues were matched with the row's as the scan read
            // them, and stay at the row's places where they are the same.
            requirePlacedCues(ctx, m_path.toStdString(), track, m_proposal.cuesNowOn("engine", sourceId));
        }
        const infrastructure::onelibrary::NamesForNewCues names(writer.oneLibrary);
        auto *engine = dynamic_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(writer.writer.get());
        // A stored copy taken from Engine goes back where Engine had it:
        // the shift it was read with taken off, the positions written as
        // Engine's own. Whose timeline those were on is not known (a copy
        // an earlier build took from a row Engine's rekordbox import left
        // unplayed holds rekordbox's), so the row's mark is left as it is.
        // Otherwise on rekordbox's timeline: an Engine writer takes the
        // file's shift off (and the mark with it, when that is known).
        const bool asStored = engine && m_proposal.cuesEngineShiftMs;
        std::vector<domain::CuePoint> cues = asStored ? cuesAsEngineStored(m_proposal, sourceId)
                                           : engine ? cuesForEngine(m_proposal, sourceId)
                                                    : cuesForPioneer(m_proposal, m_format.toStdString(), sourceId);
        // Where the track's cues were first (#192), just before they are
        // written. A record that cannot be written leaves the track alone,
        // its rating with it.
        domain::Track row = track;
        row.format = m_format.toStdString();
        row.sourceId = sourceId;
        for (const auto &ref : track.catalogRows) {
            if (ref.format == row.format && ref.sourceId == sourceId) {
                row.analysisFile = ref.analysisFile;
            }
        }
        int startCuesScanned = 0;
        int startCuesReplaced = 0;
        try {
            // The track's cues in the first second stay where they are: the
            // ones it has now, not at the scan (#264).
            std::vector<domain::CuePoint> under =
                cuesOnStickNow(ctx, m_path.toStdString(), row, engine)
                    .value_or(m_proposal.cuesNowOn(m_format.toStdString(), sourceId));
            bool firstWrite = true;
            const std::vector<domain::CuePoint> &before = cuesBeforeSave(ctx, row, under, &firstWrite);
            // Counted as the page counts them (startCuesReplaced()).
            (void)domain::writtenOverStartCues(m_proposal.cuesNowOn(m_format.toStdString(), sourceId),
                                               m_proposal.cuesFor(m_format.toStdString(), sourceId), engine != nullptr,
                                               &startCuesScanned);
            if (engine) {
                // The backup may hold rekordbox's whole milliseconds: a cue
                // only that rounding away stays where Engine has it.
                std::vector<domain::CuePoint> now = cuesForRecord(ctx, m_path.toStdString(), row, engine);
                if (asStored) {
                    // At Engine's own positions, like the cues written: the
                    // same cues in the same order. Which are in the first
                    // second is told on rekordbox's timeline.
                    std::vector<domain::CuePoint> own;
                    for (std::size_t i = 0; i < under.size() && i < now.size(); ++i) {
                        if (now[i].isLoop || !domain::startCuesOf({under[i]}).empty()) {
                            own.push_back(now[i]);
                        }
                    }
                    under = std::move(own);
                }
                infrastructure::engine::shiftCuePositions(now, asStored ? 0.0 : engine->storedCuesShiftMs(sourceId));
                cues = domain::keepExistingPlaces(std::move(cues), now);
            }
            cues = domain::writtenOverStartCues(under, std::move(cues), engine != nullptr, &startCuesReplaced,
                                                engine && !asStored ? engine->cueTimelineShiftMs(sourceId) : 0.0);
            if (!firstWrite) {
                // This save wrote the file already: counted against what it
                // held before that.
                (void)domain::writtenOverStartCues(before, m_proposal.cuesFor(m_format.toStdString(), sourceId),
                                                   engine != nullptr, &startCuesReplaced);
            }
            recordCueWrite(ctx, m_path.toStdString(), row, cues, "restore-metadata", engine,
                           asStored ? CueListTimeline::AsStored : CueListTimeline::Rekordbox,
                           m_proposal.cueOrigins ? &*m_proposal.cueOrigins : nullptr, &m_proposal.datCues,
                           m_proposal.datCuesFile);
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            throw;  // the save's own answer for a damaged row (save_loop.cpp)
        } catch (const std::exception &e) {
            sayOriginsNotRecorded(ctx, LogTag, row, e);
            return ChangeOutcome::skip();
        }
        if (asStored) {
            engine->writeEngineStoredCues(sourceId, cues);
        } else {
            writer.writer->writeHotCues(sourceId, cues);
        }
        if (!engine) {
            m_cuesWritten = cues;
        }
        noteStartCuesReplaced(ctx, track.title.empty() ? track.filename : track.title, m_format.toStdString(), sourceId,
                              LogTag, startCuesScanned, startCuesReplaced);
        // Counted, because FormatWriteSession throws a scratch copy away
        // on a cancel when nothing was applied to it. Engine and
        // OneLibrary cues are written INTO that copy, so leaving them
        // uncounted meant a cancelled save could discard the copy
        // holding them while the summary still counted the tracks as
        // restored. rekordbox cues are exempt only because they live in
        // ANLZ files the session does not manage.
        wroteIntoWriteRoot = m_format != "rekordbox";
        const std::size_t written = engine ? cues.size() : infrastructure::rekordbox::writableCues(cues).size();
        ctx.log().record(std::string(LogTag) + ": wrote " + std::to_string(written) + " cue(s) onto " + m_format.toStdString() + " track id=" + sourceId + " (\"" +
                         track.title + "\")");

        if (writer.mirror && !track.filePath.empty()) {
            const QString failed =
                mirrorCuesToSharingRowsOrExplain(*writer.mirror, track.filePath, deviceLibraryCueFiles(ctx, m_path, sourceId),
                                                 cues, ctx, LogTag, QStringLiteral("restore the cues"));
            if (!failed.isEmpty()) {
                return ChangeOutcome::failure(failed);
            }
        }
    }

    m_ratingLeftAlone = false;
    m_genreWritten = false;
    const AnnotationOutcome annotation = applyAnnotation(ctx, writer, m_format, m_path, sourceId, m_proposal,
                                                         m_checkOneLibraryRating && !m_proposal.cuesOffered
                                                             ? &m_oneLibraryRatingAsRead
                                                             : nullptr);
    // #440: OneLibrary's rating changed since the page read it, or cannot be
    // read: the rating is left alone in both halves, and the track named.
    if (annotation.ratingLeftAlone) {
        m_ratingLeftAlone = true;
        const std::string title = track.title.empty() ? track.filename : track.title;
        using RatingSinceRead = infrastructure::onelibrary::OneLibraryCueWriter::RatingSinceRead;
        const RatingSinceRead since = *annotation.ratingLeftAlone;
        ctx.addSummaryNote(ratingSinceReadNote(title, since, m_oneLibraryRatingAsRead ? *m_oneLibraryRatingAsRead : infrastructure::onelibrary::OneLibraryRatingsAsRead{},
                                               annotation.ratingFound, m_oneLibraryRatingNever));
        ctx.log().record(std::string(LogTag) + ": left the rating of \"" + title + "\" (" + m_format.toStdString()
                         + ", id=" + sourceId + ") alone: OneLibrary's "
                         + (since == RatingSinceRead::Unreadable    ? "rating could not be read again at Save"
                            : since == RatingSinceRead::RowsChanged ? "rows of it changed after it was staged"
                                                                    : "rating changed on the stick after it was staged"));
        if (wroteIntoWriteRoot) {
            writer.session.noteItemApplied();
        }
        return ChangeOutcome::leaveAlone(since == RatingSinceRead::Changed || since == RatingSinceRead::RowsChanged
                                             ? LeftAloneReason::ChangedSinceStaged
                                             : LeftAloneReason::Other);
    }
    // Every format, rekordbox included: the rating goes into
    // session.writeRoot()/rekordbox/export.pdb, which IS the scratch
    // copy when this save has one. Only the cue write above is exempt
    // for rekordbox, and only because ANLZ files are not the session's.
    if (annotation.wroteToWriteRoot) {
        wroteIntoWriteRoot = true;
    }
    m_genreWritten = annotation.genreWritten;
    if (!annotation.genreFailed.empty()) {
        const std::string title = track.title.empty() ? track.filename : track.title;
        ctx.addSummaryNote(QStringLiteral("The genre of \"%1\" could not be written into Engine DJ (%2), and it "
                                          "keeps its own. Check the stick, then try again.")
                               .arg(QString::fromStdString(title), QString::fromStdString(annotation.genreFailed)));
        // The genre was all it had to write: nothing written, left alone.
        if (!m_proposal.ratingOffered && !m_proposal.commentOffered && !m_proposal.cuesOffered) {
            if (wroteIntoWriteRoot) {
                writer.session.noteItemApplied();
            }
            return ChangeOutcome::leaveAlone(LeftAloneReason::Other);
        }
    }
    if (annotation.genreUnread) {
        const std::string title = track.title.empty() ? track.filename : track.title;
        ctx.addSummaryNote(QStringLiteral("The genre of \"%1\" was left alone: its genre in Engine DJ could not be "
                                          "read, and is never written over. Check the stick, then try again.")
                               .arg(QString::fromStdString(title)));
        if (!m_proposal.ratingOffered && !m_proposal.commentOffered && !m_proposal.cuesOffered) {
            if (wroteIntoWriteRoot) {
                writer.session.noteItemApplied();
            }
            return ChangeOutcome::leaveAlone(LeftAloneReason::Other);
        }
    }
    if (annotation.genreLeftAlone) {
        const std::string title = track.title.empty() ? track.filename : track.title;
        ctx.addSummaryNote(QStringLiteral("The genre of \"%1\" was left alone: it changed in Engine DJ after you chose this. "
                                          "Look at it again on this page and choose anew.")
                               .arg(QString::fromStdString(title)));
        // The genre was all it had to write: left alone, offered again.
        if (!m_proposal.ratingOffered && !m_proposal.commentOffered && !m_proposal.cuesOffered) {
            if (wroteIntoWriteRoot) {
                writer.session.noteItemApplied();
            }
            return ChangeOutcome::leaveAlone(LeftAloneReason::ChangedSinceStaged);
        }
    }

    // Once per track, not once per write. FormatWriteSession throws a
    // scratch copy away on a cancel when nothing was applied to it, so
    // this has to be counted -- Engine and OneLibrary writes go INTO
    // that copy -- but the same count is the "N update(s)" the commit
    // log reports, and a track that got both cues and a rating is still
    // one track. rekordbox's CUES are the only exemption: they live in
    // per-track ANLZ files the session does not manage. Its rating is
    // not exempt -- that goes into the session's own export.pdb.
    if (wroteIntoWriteRoot) {
        writer.session.noteItemApplied();
    }

    if (!annotation.ok) {
        if (!annotation.error.isEmpty()) {
            return ChangeOutcome::failure(annotation.error);
        }
        return ChangeOutcome::failure("The restored rating could not be written into export.pdb for \"" +
                                      QString::fromStdString(track.title) + "\".");
    }
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> RestoreMetadataChange::rowsByNumber() const
{
    return {{m_format.toStdString(), m_path.toStdString(), m_sourceId.toStdString(), m_proposal.stickTrack.filePath}};
}

}  // namespace seabass::gui
