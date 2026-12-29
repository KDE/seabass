// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/change_helpers.hpp"

#include <QStringList>

#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>

#include "application/path_key.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/stick_layout.hpp"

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

QString mirrorCuesOrExplain(infrastructure::onelibrary::OneLibraryCueWriter &mirror,
                            const std::string &filePath, const std::vector<domain::CuePoint> &cues,
                            SaveContext &ctx, const std::string &logTag, const QString &what)
{
    try {
        if (!mirror.hasTrackAtPath(filePath)) {
            ctx.log().record(logTag + ": " + mirror.whyNotMirrored());
            return {};
        }
        mirror.writeCuesForPath(filePath, cues);
        ctx.log().record(logTag + ": also wrote into OneLibrary");
        return {};
    } catch (const std::exception &e) {
        ctx.log().record(logTag + ": OneLibrary write failed: " + e.what());
        return QStringLiteral("Could not %1 in Device Library Plus: %2. The save stops here and puts back "
                              "what this change wrote, so DeviceLibrary and Device Library Plus stay in "
                              "agreement.")
            .arg(what, QString::fromUtf8(e.what()));
    }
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

const infrastructure::rekordbox::AnlzPathIndex *sharedAnlzPathIndex(SaveContext &ctx, const QString &pioneerRoot)
{
    SharedAnlzIndex &shared = ctx.shared<SharedAnlzIndex>(
        "anlz-index:" + pioneerRoot.toStdString(), [&]() {
            auto holder = std::make_unique<SharedAnlzIndex>();
            try {
                holder->index = std::make_unique<infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot.toStdString());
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
        "onelibrary-analysis:" + application::normalizedPathKey(pioneerRoot), [&]() {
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
    // As the writer decides it: without the .EXT it writes neither file. One
    // that cannot be looked at is named, so that its backup says so.
    const fs::path ext = pathFromUtf8(infrastructure::rekordbox::extAnlzPath(pioneerRoot, named->second));
    std::error_code ec;
    const fs::file_status status = fs::status(ext, ec);
    if (status.type() != fs::file_type::none && status.type() != fs::file_type::unknown && !fs::is_regular_file(status)) {
        return {};
    }
    return infrastructure::rekordbox::rekordboxCueFilesFor(pioneerRoot, named->second);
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
    const std::string key = "onelibrary-writer:" + application::normalizedPathKey(pioneerRoot);
    // The checkpoint hangs off creation, not off FormatWriteSession: this
    // format never gets a scratch copy (hint = 0, see below), so that
    // session's commit() returns before it could do anything, and it
    // holds no reference to this writer. make() runs once per key per
    // save, so the hook is registered once however many features mirror.
    bool created = false;
    auto &writer = ctx.shared<infrastructure::onelibrary::OneLibraryCueWriter>(key, [&]() {
        created = true;
        return std::make_unique<infrastructure::onelibrary::OneLibraryCueWriter>(pioneerRoot, realStickRoot);
    });
    if (created) {
        // Its cue writes land in the stick's analysis files as well as in
        // exportLibrary.db (#59), and those files are not the database a
        // caller backs up before it writes. A change declares the ones its
        // row names (filesWrittenFor()), so they are in the backup by now;
        // any other is backed up here, once per save, just before the
        // writer first touches it, so Undo and a rolled-back change put it
        // back with the rest. None is copied twice.
        writer.setBeforeCueFileWrite([&ctx](const std::string &file) { ctx.backupOnce(file, "onelibrary-cues"); });
        // So a rolled-back save folds THIS database, whatever the change
        // that failed happened to touch.
        ctx.noteWalDatabase(
            infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot),
            [](const std::string &db) { return infrastructure::onelibrary::OneLibraryCueWriter::foldLogOf(db); },
            [&ctx, key]() {
                auto *live = ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(key);
                return live != nullptr && live->hasWritten();
            });
        // Looked up by key rather than captured by reference: a rolled
        // back change destroys every shared() writer (SaveContext::
        // rollBackChange) before the hooks run, so on that path there is
        // nothing to fold and sharedIfPresent() says so; a captured
        // reference would dangle instead.
        ctx.onFinish([&ctx, key](bool ok) {
            if (auto *live = ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(key)) {
                // Folded on every path, cancelled or not: rows that landed
                // belong in the database rather than in a log, and a fold
                // that did not happen is a warning the save carries either
                // way. ok is unused now -- the answer does not depend on it.
                (void)ok;
                live->finishWriting();
            }
        });
    }
    return writer;
}

infrastructure::engine::LibdjinteropEngineCueWriter &sharedEngineCueWriter(SaveContext &ctx,
                                                                           const std::string &engineLibraryPath)
{
    // Keyed by the normalised path, like the write session below: the
    // callers hand this path in from a page, a change's own member and a
    // derived sibling, and on Windows those spell separators differently.
    const std::string key = "engine-cue-writer:" + application::normalizedPathKey(engineLibraryPath);
    return ctx.shared<infrastructure::engine::LibdjinteropEngineCueWriter>(key, [&]() {
        auto writer = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(engineLibraryPath);
        useSaveLeadIns(ctx, *writer, engineLibraryPath);
        return writer;
    });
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
    };
    std::shared_ptr<Rates> rates;
    // What every writer of this stick left out of the save for the
    // lead-in shift (#50), said once the save has landed.
    std::shared_ptr<infrastructure::engine::LibdjinteropEngineCueWriter::LeadInShiftDrops> drops;
};

// One warning for all that a save left out for the same reason, once it has
// landed: `sentence` with %1 for the titles, the first five of them.
void noteLeftOut(SaveContext &ctx, const std::string &why, const std::string &title, const QString &sentence)
{
    bool created = false;
    auto &titles = ctx.sharedForWholeSave<QStringList>(why, [&]() {
        created = true;
        return std::make_unique<QStringList>();
    });
    titles << QString::fromStdString(title);
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&titles, sentence](const SaveContext::AfterCommit &after) {
        if (after.appliedIds.isEmpty()) {
            return;  // the save went back whole
        }
        constexpr int Named = 5;
        QString names = titles.mid(0, Named).join(QStringLiteral(", "));
        if (titles.size() > Named) {
            names += QStringLiteral(" and %1 more").arg(titles.size() - Named);
        }
        throw std::runtime_error(sentence.arg(names).toStdString());
    });
}

}  // namespace

void noteLeftUnrepaired(SaveContext &ctx, const std::string &title)
{
    ctx.log().record("consistency: \"" + title + "\" not repaired: OneLibrary lists the entry whose file is missing, and "
                     "not the one that would replace it");
    noteLeftOut(ctx, "entries-left-unrepaired", title,
                QStringLiteral("%1 not repaired: OneLibrary lists the entry whose file is missing, but not the one that "
                               "would replace it. Export these tracks to the stick from rekordbox again, then scan "
                               "again"));
}

bool filesAreAsScanned(SaveContext &ctx, const domain::LibraryConsistencyIssue &issue, const QString &catalog)
{
    enum class File { There, Missing, CannotTell };
    const auto look = [](const std::string &path) {
        try {
            const fs::path file = pathFromUtf8(path);
            const infrastructure::Looked looked = infrastructure::lookAt(file);
            const std::error_code doubt = infrastructure::doubtAboutName(file);
            if (looked.cannotTell() || (doubt && (looked.notThere() || doubt.category() == infrastructure::nameTroubleCategory()))) {
                return File::CannotTell;
            }
            return looked.isFile() ? File::There : File::Missing;
        } catch (const std::exception &) {
            return File::CannotTell;
        }
    };
    const auto leave = [&ctx](const domain::Track &track, const char *key, const std::string &why, const QString &sentence) {
        ctx.log().record("consistency: left alone, " + why + ": " + track.filePath);
        noteLeftOut(ctx, key, track.title.empty() ? track.filename : track.title, sentence);
        return false;
    };
    const auto inDoubt = [&leave](const domain::Track &track) {
        return leave(track, "entries-file-in-doubt", "whether the file is there could not be told",
                     QStringLiteral("%1 left as it was in the library: Seabass could not tell whether the file is on the "
                                    "stick. Check the stick, then scan again"));
    };

    if (!infrastructure::lookAt(pathFromUtf8(catalog.toStdString())).isFolder()) {
        return inDoubt(issue.survivor ? *issue.survivor : issue.brokenGroup.empty() ? domain::Track{} : issue.brokenGroup.front());
    }
    for (const domain::Track &broken : issue.brokenGroup) {
        if (broken.filePath.empty()) {
            continue;  // names no file, so none came back
        }
        const File file = look(broken.filePath);
        if (file == File::CannotTell) {
            return inDoubt(broken);
        }
        if (file == File::There) {
            return leave(broken, "entries-file-back", "the file is there again",
                         QStringLiteral("%1 left as it was in the library: the file is on the stick again. Scan again to "
                                        "see what is still missing"));
        }
    }
    if (issue.survivor) {
        const File file = look(issue.survivor->filePath);
        if (file == File::CannotTell) {
            return inDoubt(*issue.survivor);
        }
        if (file == File::Missing) {
            return leave(*issue.survivor, "entries-kept-file-gone", "the file of the copy to keep is not there",
                         QStringLiteral("%1 not repaired: the file of the copy that would be kept is no longer on the "
                                        "stick. Put it back if you still have it, then scan again"));
        }
    }
    return true;
}

void noteGroupLeft(SaveContext &ctx, const std::string &title)
{
    ctx.log().record("cleanup: left the group of \"" + title + "\" alone: OneLibrary lists a copy to remove, and not "
                     "the one to keep");
    noteLeftOut(ctx, "groups-left", title,
                QStringLiteral("%1 not cleaned up: OneLibrary lists a copy that would be removed, but not the one to "
                               "keep. Export these tracks to the stick from rekordbox again, then scan again"));
}

void noteGroupLeftForAnotherFile(SaveContext &ctx, const std::string &title)
{
    ctx.log().record("cleanup: left the group of \"" + title + "\" alone: OneLibrary's entry for a copy to remove is, or "
                     "may be, for another file with almost the same name");
    noteLeftOut(ctx, "groups-left-another-file", title,
                QStringLiteral("%1 not cleaned up: OneLibrary's entry for a copy that would be removed may belong to "
                               "another file with almost the same name. Remove the copy you don't need in rekordbox, "
                               "export to the stick again, then scan again"));
}

namespace
{

SaveLeadIns &saveLeadIns(SaveContext &ctx, const std::string &realEngineLibraryPath)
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

void useSaveLeadIns(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineCueWriter &writer,
                    const std::string &realEngineLibraryPath)
{
    SaveLeadIns &leadIns = saveLeadIns(ctx, realEngineLibraryPath);
    writer.countLeadInShiftDropsInto(leadIns.drops);
    writer.setLeadInSource([rates = leadIns.rates](const std::string &file) { return rates->cache.leadInOf(file); });
    writer.setSampleRateSource([rates = leadIns.rates](const std::string &file) { return rates->cache.rateOf(file); });
}

void useSaveRates(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineReader &reader,
                        const std::string &realEngineLibraryPath)
{
    reader.setSampleRateSource([rates = saveLeadIns(ctx, realEngineLibraryPath).rates](const std::string &file) {
        return rates->cache.rateOf(file);
    });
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
                                              const std::string &label)
{
    // The database, not the feature -- see the header for what went
    // wrong while this was keyed the other way.
    const std::string key = writeSessionKey(format, catalogPath);
    // OneLibrary never gets a scratch copy, whatever it was asked for.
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
    const int hint = format == "onelibrary" ? 0 : itemCountHint;
    // For the whole save: a failed change is rolled back, and the session
    // still has to commit what the changes before it wrote.
    return ctx.sharedForWholeSave<FormatWriteSession>(key, [&]() {
        return std::make_unique<FormatWriteSession>(format, catalogPath, hint, label, ctx);
    });
}

FormatWriteSession *existingFormatWriteSession(SaveContext &ctx, const std::string &format,
                                               const std::string &catalogPath)
{
    return ctx.sharedForWholeSaveIfPresent<FormatWriteSession>(writeSessionKey(format, catalogPath));
}

namespace
{
// The file each row of a library names, by the row's number.
struct FilesByRow
{
    std::unordered_map<std::string, std::string> files;
};
}  // namespace

bool rowIsAnotherSong(SaveContext &ctx, const domain::Track &track, const QString &format, const QString &path)
{
    if (track.isUnreferenced || track.filePath.empty()) {
        return false;
    }
    const std::string own = format.toStdString();
    const auto isAnother = [&](const std::string &in, const std::string &id) {
        const std::string at = in == own ? path.toStdString() : infrastructure::catalogPathFor(in, path.toStdString());
        if (at.empty() || id.empty()) {
            return false;
        }
        // Not to be cancelled: that would come out as a failure of the save,
        // which looks for a cancel itself before the next change.
        const FilesByRow &now = ctx.sharedForWholeSave<FilesByRow>("files-by-row:" + in + ":" + at, [&] {
            auto read = std::make_unique<FilesByRow>();
            for (const domain::Track &row : LibraryCatalogCache::instance().tracksFor(
                     in, at, LibraryCatalogCache::Detail::Tracks, application::NullProgressReporter::instance(),
                     application::CancellationToken::none())) {
                read->files.emplace(row.sourceId, row.filePath);
            }
            return read;
        });
        const auto row = now.files.find(id);
        if (row == now.files.end() || application::samePath(row->second, track.filePath)) {
            return false;
        }
        ctx.log().record("row " + id + " of " + in + " was " + track.filePath + " on the page and is "
                         + (row->second.empty() ? "without a file" : row->second) + " now: left alone");
        return true;
    };
    return track.catalogRows.empty()
        ? isAnother(track.format.empty() ? own : track.format, track.sourceId)
        : std::any_of(track.catalogRows.begin(), track.catalogRows.end(),
                      [&](const domain::CatalogRowRef &row) { return isAnother(row.format, row.sourceId); });
}

}  // namespace seabass::gui
