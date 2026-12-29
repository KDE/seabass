// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <QStringList>

#include "application/path_key.hpp"
#include "application/ports/cue_writer.hpp"
#include "application/ports/library_cleanup_writer.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/moved_tag_links.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/onelibrary_cue_writer_adapter.hpp"
#include "gui/product_names.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/engine/libdjinterop_engine_cleanup_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/stick_layout.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cleanup_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// The library a row is listed in, as a note names it.
QString libraryNameOf(const std::string &format)
{
    if (format == "rekordbox") {
        return productName(domain::product_names::kRekordbox);
    }
    if (format == "onelibrary") {
        return QStringLiteral("OneLibrary");
    }
    return productName(domain::product_names::kEngineDj);
}

// One format's writers for a clean-up. Which files a cleanup overwrites is
// answered by filesWrittenFor() in change_helpers -- one definition, so
// what the save declares and what it backs up cannot disagree.
struct CleanupFormatContext
{
    std::unique_ptr<application::CueWriter> cueWriter;
    std::unique_ptr<application::LibraryCleanupWriter> cleanupWriter;
    // Non-empty only for rekordbox, used to best-effort also write
    // cues into OneLibrary/exportLibrary.db if it exists alongside
    // export.pdb on this stick.
    std::string pioneerRoot;
};

// oneLibrarySourceIdToPath is only consulted when format == "onelibrary"
// (the adapters' own comments explain why sourceId alone isn't enough for
// this format).
//
// writeRoot: where the format's *shared database* writers (cleanupWriter
// always; cueWriter too for engine/onelibrary, whose cue writes hit that
// same shared file) should actually read/write, when the save staged it
// to fast local scratch first (FormatWriteSession) -- defaults to `path`
// itself, i.e. write straight to the stick. rekordbox's cueWriter is
// deliberately NOT redirected: it writes small per-track .ANLZ files,
// not the shared export.pdb, so staging buys it nothing (same reasoning
// as SyncPlanChange's rekordbox branch).
CleanupFormatContext makeContext(const QString &format, const QString &path, SaveContext &saveCtx,
                                 const std::unordered_map<std::string, std::string> &oneLibrarySourceIdToPath = {},
                                 std::optional<std::string> writeRoot = std::nullopt)
{
    CleanupFormatContext ctx;
    if (format == "rekordbox") {
        std::string pioneerRoot = path.toStdString();
        // The copy with the names goes.
        auto cueWriter = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(pioneerRoot);
        cueWriter->setNamesNewCues(true);
        ctx.cueWriter = std::move(cueWriter);
        ctx.cleanupWriter =
            std::make_unique<infrastructure::rekordbox::RekordboxCleanupWriter>(writeRoot.value_or(pioneerRoot));
        ctx.pioneerRoot = pioneerRoot;
    } else if (format == "engine") {
        std::string engineLibraryPath = path.toStdString();
        std::string effectivePath = writeRoot.value_or(engineLibraryPath);
        auto cueWriter = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(effectivePath);
        // effectivePath may be a scratch copy, which holds the database,
        // not the audio.
        cueWriter->setAudioRoot(engineLibraryPath);
        useSaveLeadIns(saveCtx, *cueWriter, engineLibraryPath);
        ctx.cueWriter = std::move(cueWriter);
        ctx.cleanupWriter = std::make_unique<infrastructure::engine::LibdjinteropEngineCleanupWriter>(
            effectivePath, [&saveCtx](const std::string &line) { saveCtx.log().record("cleanup: " + line); });
        std::string engineDbFile = pathToUtf8(pathFromUtf8(engineLibraryPath) / "Database2" / "m.db");
    } else {
        // onelibrary. `path` here is the PIONEER root, same as the
        // rekordbox branch -- OneLibrary lives alongside export.pdb.
        // realStickRoot is passed explicitly (not left to the adapters'
        // own pioneerRoot-parent default) because writeRoot may be a
        // scratch copy, whose parent is just a temp directory, not the
        // stick -- content.path lookups need the *real* stick root
        // regardless of where exportLibrary.db itself is being read from
        // right now.
        std::string pioneerRoot = path.toStdString();
        std::string effectivePath = writeRoot.value_or(pioneerRoot);
        std::string realStickRoot = pathToUtf8(pathFromUtf8(pioneerRoot).parent_path());
        auto adapter =
            std::make_unique<OneLibraryCueWriterAdapter>(effectivePath, oneLibrarySourceIdToPath, realStickRoot);
        // Through the save's one writer for this database, like
        // RestoreMetadataChange. Without it this adapter opened its own,
        // which pays a second SQLCipher key derivation, throws its
        // staleness guard the moment the shared writer writes, and -- since
        // nothing checkpoints it -- leaves the write-ahead log for SQLite
        // to fold at close. pioneerRoot, never effectivePath: OneLibrary
        // gets a scratch copy only in a save of playlist edits alone, which
        // a cleanup never is, so the shared writer is the one against the
        // real stick (and with realStickRoot given, sharedOneLibraryWriter
        // never points a new one at a copy).
        auto &shared = sharedOneLibraryWriter(saveCtx, pioneerRoot, realStickRoot);
        adapter->useSharedWriter(shared);
        adapter->setNamesNewCues(true);
        ctx.cueWriter = std::move(adapter);
        auto cleanupAdapter = std::make_unique<OneLibraryCleanupWriterAdapter>(effectivePath, realStickRoot);
        // Through the same writer: a private one here closes the only
        // connection when it goes, folding the log and moving the file out
        // from under the shared writer's staleness baseline.
        cleanupAdapter->useSharedWriter(shared);
        ctx.cleanupWriter = std::move(cleanupAdapter);
    }
    return ctx;
}

// The writers of one save's clean-ups for one format (SaveContext::
// shared): the database backed up once, a scratch copy for a big batch
// (FormatWriteSession), the format's writers on that write root, and the
// pending-deletion manifest every removed copy is appended to. OneLibrary's
// adapters are bound to the tracks they write, so that format gets one
// context per group.
struct CleanupWriterContext
{
    CleanupWriterContext(const QString &format, const QString &path, int itemCountHint, SaveContext &ctx,
                         const std::unordered_map<std::string, std::string> &oneLibrarySourceIdToPath)
        : session(sharedFormatWriteSession(ctx, format.toStdString(), path.toStdString(), itemCountHint,
                                            "duplicate-file-cleanup")),
          manifest(pathToUtf8(infrastructure::paths::stickPendingDeletions(pathFromQString(path).parent_path())))
    {
        std::optional<std::string> writeRoot;
        if (session.usesScratch()) {
            writeRoot = session.writeRoot();
        }
        context = makeContext(format, path, ctx, oneLibrarySourceIdToPath, writeRoot);
        effectiveRoot = session.writeRoot();
        realStickRootForOneLib = pathToUtf8(pathFromQString(path).parent_path());
        // Named in every pending-deletion entry, so the review page can
        // point at the backup that still holds the removed row.
        dbBackupId = ctx.backupIdOf(session.databaseFile());
    }

    // The save's session for this database, shared with every
    // other change that writes it -- see sharedFormatWriteSession().
    FormatWriteSession &session;
    infrastructure::cleanup::PendingDeletionManifest manifest;
    CleanupFormatContext context;
    std::string effectiveRoot;
    std::string realStickRootForOneLib;
    std::string dbBackupId;
};

}  // namespace

CleanupGroupChange::CleanupGroupChange(QString format, QString path, domain::DuplicateCleanupPlan plan,
                                        int itemCountHint)
    : m_format(std::move(format)), m_path(std::move(path)), m_plan(std::move(plan)), m_itemCountHint(itemCountHint)
{
}

QString CleanupGroupChange::id() const
{
    return "cleanup:" + m_format + ":" + QString::fromStdString(m_plan.survivor.sourceId);
}

QString CleanupGroupChange::description() const
{
    // The same answer the write sites give, not the union comparison
    // they stopped using: on a survivor whose rekordbox row has a cue its
    // Engine row lacks, the union says nothing is preserved while the
    // save writes one, and this line is what a person reads in the
    // staged list and in Undo.
    const int newCues = domain::cuesPreservedBy(m_plan);
    QString text = QStringLiteral("Clean up \"%1\": keep %2, remove %3 cop%4%5")
                       .arg(QString::fromStdString(m_plan.survivor.title), QString::fromStdString(m_plan.survivor.filename))
                       .arg(m_plan.toRemove.size())
                       .arg(m_plan.toRemove.size() == 1 ? "y" : "ies")
                       .arg(newCues > 0 ? QStringLiteral(" (%1 cue(s) preserved)").arg(newCues) : QString());
    // The cues this save does NOT carry over, said where the ones it does
    // are: moved off the kept copy's ends, or on a copy that could not be
    // lined up with it.
    if (m_plan.cuesLeftOut > 0) {
        text += QStringLiteral("; %1 cue(s) left out, as they would land outside the copy kept").arg(m_plan.cuesLeftOut);
    }
    if (m_plan.hasCuesOnUnalignedCopy) {
        text += QStringLiteral("; cues on a copy that could not be lined up are not merged");
    }
    return text;
}

QString CleanupGroupChange::verb() const
{
    return QStringLiteral("cleaned up");
}

QString CleanupGroupChange::unit() const
{
    return QStringLiteral("groups");
}

QStringList CleanupGroupChange::doomedRowFormats() const
{
    QStringList formats;
    for (const auto &format : domain::catalogsWrittenBy(m_plan)) {
        formats << QString::fromStdString(format);
    }
    return formats;
}

// Every format this group would have to write to, not just the one the
// page is showing. On an uncollapsed plan that is exactly m_format, since
// each row is its own track; a collapsed file carries the other formats'
// rows in catalogRows and they have to be declared, or the save would
// take a lock on one catalog and write another.
QStringList CleanupGroupChange::formatsTouched() const
{
    QStringList formats{m_format};
    for (const auto &format : doomedRowFormats()) {
        if (!formats.contains(format)) {
            formats << format;
        }
    }
    return formats;
}

namespace
{

// A stray file has no catalog row to remove and no sourceId a writer
// would recognise -- its sourceId is a file path -- so it never reaches a
// cleanup writer. It gets a manifest line routing it to "Delete Orphaned
// Files" and nothing else. unreferencedFilesHeldBack gets no line at all:
// the planner refused those, and this is not the place to second-guess it.
void recordStrayFilesForDeletion(infrastructure::cleanup::PendingDeletionManifest &manifest,
                                 const domain::DuplicateCleanupPlan &plan, const std::string &format,
                                 application::OperationLog &log)
{
    for (const auto &stray : plan.unreferencedFilesToDelete) {
        infrastructure::cleanup::PendingDeletion pending;
        pending.format = format;
        pending.filePath = stray.filePath;
        pending.title = stray.title;
        pending.artist = stray.artist;
        manifest.append(pending);
        log.record("cleanup: no catalog references \"" + stray.filePath
                   + "\"; recorded for deletion, kept copy is id=" + plan.survivor.sourceId);
    }
}

// True when the merged cue set has to be written onto the survivor's row
// in each catalog.
//
// Not `mergedCuesForSurvivor.size() > survivor.cues.size()`, which is
// what this was and which loses cues. `plan.survivor` is COLLAPSED, so
// its `cues` is already the union across its own catalog rows
// (collapse_catalog_rows.cpp folds them with mergeCues). The comparison
// therefore asked "did the group add anything the survivor has
// SOMEWHERE", when the question each write site needs answered is "does
// THIS catalog's row have it".
//
// File X with a rekordbox row {A,B} and an Engine row {}, duplicate Y
// with an Engine row {A}: the merged set is {A,B}, the same size as the
// survivor's union, so nothing was written -- and the secondary loop
// then removed Y's Engine row. Engine kept X's row with no cues at all.
// That is the loss the per-catalog ordering further down exists to
// prevent; the ordering was right and the trigger was not.
//
// The rule itself lives in the domain (domain::catalogNeedsMergedCues):
// it is a question about a plan and a format, with no writer in it, and
// keeping it here left it unreachable from any test -- which is how the
// version before it went wrong unnoticed.
//
// True when any catalog needs the write: what filesToBackup() and
// writesToCatalog() ask, since a save must back up everything any site
// may touch.
bool writesMergedCues(const domain::DuplicateCleanupPlan &plan)
{
    if (plan.survivor.catalogRows.empty()) {
        return domain::catalogNeedsMergedCues(plan, std::string());
    }
    return std::any_of(plan.survivor.catalogRows.begin(), plan.survivor.catalogRows.end(),
                       [&plan](const domain::CatalogRowRef &row) {
                           return domain::catalogNeedsMergedCues(plan, row.format);
                       });
}

// What a clean-up writes of the kept copy's row in `format`. OneLibrary's own
// analysis files only where its row gets the merged cues.
WriteScope scopeFor(const domain::DuplicateCleanupPlan &plan, const std::string &format)
{
    return {.cueData = format != "onelibrary" || domain::catalogNeedsMergedCues(plan, format),
            .catalogRows = true,
            .oneLibraryMirror = true};
}

// True when applying this plan would write nothing to any catalog: no row
// to remove, no cue to merge onto the survivor, no field to fill in.
//
// Not only the all-stray group. The commonest shape on a real stick is one
// catalogued row plus one stray copy of it: the catalogued row survives,
// so the plan's only removal is a file, and a stray carries no cues, bpm,
// key or artwork to propagate. Such a plan is a line in the
// pending-deletion manifest and nothing else -- opening a write session
// for it would back up the database, possibly copy the whole file to
// scratch and back, and change not one byte of it.
bool writesToCatalog(const domain::DuplicateCleanupPlan &plan)
{
    if (writesMergedCues(plan)) {
        return true;
    }
    if (plan.bpmForSurvivor || plan.keyForSurvivor || plan.artworkPathForSurvivor || plan.playCountForSurvivor
        || plan.lastPlayedAtForSurvivor) {
        return true;
    }
    return std::any_of(plan.toRemove.begin(), plan.toRemove.end(),
                       [](const domain::Track &t) { return !t.isUnreferenced; });
}

}  // namespace

// A cleanup merges cues onto the survivor, then removes the doomed rows and
// repoints playlists -- catalog rows and the OneLibrary copy of them.
//
// The doomed tracks' own analysis files are deliberately absent: a cleanup
// removes their catalog rows, it does not write their cue files. Only the
// survivor's is written.
//
// A plan that writes to no catalog backs nothing up. It is a line in the
// pending-deletion manifest and nothing else, so declaring files for it
// would have Undo restore files this save never touched.
std::string nameInDoubtOf(const domain::DuplicateCleanupPlan &plan, infrastructure::NameListings &listings)
{
    std::string said;
    const auto doubted = [&](const domain::Track &copy) {
        if (const std::error_code trouble = infrastructure::nameTroubleAt(copy.filePath, &listings)) {
            said = copy.filePath + ": " + trouble.message();
        }
        return !said.empty();
    };
    if (!doubted(plan.survivor)) {
        (void)std::any_of(plan.toRemove.begin(), plan.toRemove.end(), doubted);
    }
    return said;
}

KeptCopyFile keptCopyFile(const domain::DuplicateCleanupPlan &plan, std::string *inDoubt,
                          infrastructure::NameListings *listings)
{
    infrastructure::NameListings own;
    std::string said = nameInDoubtOf(plan, listings ? *listings : own);
    if (!said.empty()) {
        if (inDoubt) {
            *inDoubt = std::move(said);
        }
        return KeptCopyFile::NameInDoubt;
    }
    return keptCopyOnStick(plan);
}

KeptCopyFile keptCopyOnStick(const domain::DuplicateCleanupPlan &plan)
{
    const auto look = [](const std::string &utf8Path) {
        try {
            return infrastructure::lookAt(pathFromUtf8(utf8Path));
        } catch (const std::exception &) {
            return infrastructure::Looked{};  // cannot tell
        }
    };
    const infrastructure::Looked kept = look(plan.survivor.filePath);
    if (kept.isFile()) {
        // Planned around missing files (#438): each must still be gone.
        const bool cameBack = std::any_of(plan.missingFiles.begin(), plan.missingFiles.end(),
                                          [&](const std::string &file) { return !look(file).notThere(); });
        return cameBack ? KeptCopyFile::MissingCameBack : KeptCopyFile::Fine;
    }
    if (kept.cannotTell()) {
        return KeptCopyFile::CannotTell;
    }
    const bool anotherMayPlay = std::any_of(plan.toRemove.begin(), plan.toRemove.end(), [&](const domain::Track &t) {
        return !look(t.filePath).notThere();
    });
    return anotherMayPlay ? KeptCopyFile::Missing : KeptCopyFile::Fine;
}

namespace
{
// A spread of the library this large is enough to tell "most of it is gone"
// from a few deleted songs, without looking at every file of a big one.
constexpr size_t LibrarySpread = 400;
// A folder whose every listed file is gone says something of the stick only
// when it held more than the one song.
constexpr size_t FolderOfMany = 2;

std::string folderKeyOf(const std::string &file)
{
    return application::normalizedPathKey(pathToUtf8(pathFromUtf8(file).parent_path()));
}

bool looksGone(const std::string &file)
{
    try {
        return !infrastructure::lookAt(pathFromUtf8(file)).isFile();
    } catch (const std::exception &) {
        return true;  // cannot tell: in doubt, gone
    }
}
}  // namespace

MissingFilesWide::MissingFilesWide(const std::vector<domain::Track> &library)
{
    std::unordered_map<std::string, bool> seen;
    for (const auto &track : library) {
        if (track.isUnreferenced || track.filePath.empty() || !track.streamingSource.empty()) {
            continue;
        }
        if (!seen.emplace(application::normalizedPathKey(track.filePath), true).second) {
            continue;
        }
        m_files.push_back(track.filePath);
        m_byFolder[folderKeyOf(track.filePath)].push_back(track.filePath);
    }
}

bool MissingFilesWide::looksWide(const std::string &missingFile)
{
    const std::string key = folderKeyOf(missingFile);
    auto known = m_folderLooksWide.find(key);
    if (known == m_folderLooksWide.end()) {
        bool wide = false;
        try {
            wide = !infrastructure::lookAt(pathFromUtf8(missingFile).parent_path()).isFolder();
        } catch (const std::exception &) {
            wide = true;
        }
        if (!wide) {
            const auto listed = m_byFolder.find(key);
            if (listed != m_byFolder.end() && listed->second.size() >= FolderOfMany) {
                wide = std::all_of(listed->second.begin(), listed->second.end(), looksGone);
            }
        }
        known = m_folderLooksWide.emplace(key, wide).first;
    }
    if (known->second) {
        return true;
    }
    if (!m_mostGone) {
        const size_t step = std::max<size_t>(1, m_files.size() / LibrarySpread);
        size_t looked = 0;
        size_t gone = 0;
        for (size_t i = 0; i < m_files.size(); i += step) {
            ++looked;
            gone += looksGone(m_files[i]) ? 1 : 0;
        }
        m_mostGone = looked > 0 && 2 * gone >= looked;
    }
    return *m_mostGone;
}

PlannedAroundMissing planAroundMissingFiles(const domain::DuplicateGroup &group, MissingFilesWide &wide,
                                            bool everyLibraryRead)
{
    PlannedAroundMissing result;
    std::vector<size_t> missing;
    bool anyThere = false;
    for (size_t i = 0; i < group.tracks.size(); ++i) {
        infrastructure::Looked looked;
        try {
            looked = infrastructure::lookAt(pathFromUtf8(group.tracks[i].filePath));
        } catch (const std::exception &) {
        }
        if (looked.notThere()) {
            missing.push_back(i);
        } else if (looked.isFile()) {
            anyThere = true;
        } else {
            result.answer = AroundMissing::CannotTell;
            result.namedFile = group.tracks[i].filePath;
            return result;
        }
    }
    if (missing.empty() || !anyThere) {
        return result;
    }
    result.plan = domain::DuplicateCleanupPlanner::plan(group, missing);
    if (result.plan.toRemove.empty() || result.plan.missingFiles.empty()) {
        return result;
    }
    // Each missing file, not only the first: any of them may be one of a
    // folder gone, or spelled another way in its folder.
    for (const std::string &file : result.plan.missingFiles) {
        // A name the libraries spell one way and the folder holds another,
        // in letter case or in how an accent is stored: it may be that very
        // file, which would then be removed as a stray or left with no
        // entry.
        const fs::path folder = pathFromUtf8(file).parent_path();
        if (infrastructure::lookAt(folder).isFolder()) {
            const std::string key = application::normalizedPathKey(file);
            std::error_code error;
            for (fs::directory_iterator entry(infrastructure::longPathSafe(folder), error), end;
                 !error && entry != end; entry.increment(error)) {
                if (application::normalizedPathKey(pathToUtf8(folder / entry->path().filename())) == key) {
                    result.answer = AroundMissing::OtherSpelling;
                    result.namedFile = file;
                    return result;
                }
            }
            if (error) {
                result.answer = AroundMissing::CannotTell;
                result.namedFile = pathToUtf8(folder);
                return result;
            }
        }
        if (wide.looksWide(file)) {
            result.answer = AroundMissing::LooksWide;
            result.namedFile = file;
            return result;
        }
    }
    if (!everyLibraryRead) {
        result.answer = AroundMissing::LibraryUnread;
    } else if (result.plan.cuesOnMissingCopy) {
        result.answer = AroundMissing::CuesOnMissingCopy;
        result.namedFile = result.plan.cuesOnMissingCopyFile;
        result.library = result.plan.cuesOnMissingCopyLibrary;
    } else {
        result.answer = AroundMissing::Planned;
    }
    return result;
}

QString aroundMissingHeldText(AroundMissing answer, const QString &preferredFile, const QString &namedFile,
                              const std::string &library)
{
    const QString gone =
        QStringLiteral(": the file of the copy that would be kept, %1, is not on the stick").arg(preferredFile);
    // The other file meant, or "it" where that is the kept copy's own.
    const bool same = namedFile.isEmpty() || namedFile == preferredFile;
    switch (answer) {
    case AroundMissing::Planned:
        return {};
    case AroundMissing::NoCopyToKeep:
        return gone + QStringLiteral(". Deal with the missing file in Library Health, then scan again.");
    case AroundMissing::CannotTell:
        return gone + QStringLiteral(", and %1 could not be looked at. Check the stick, then scan again.")
                          .arg(namedFile.isEmpty() ? QStringLiteral("another copy's file") : namedFile);
    case AroundMissing::OtherSpelling:
        return gone
            + (same ? QStringLiteral(", but a file whose name differs from it only in letter case or in how an "
                                     "accent is stored is, and it may be that file.")
                    : QStringLiteral(". Nor is %1, but a file whose name differs from it only in letter case or in "
                                     "how an accent is stored is, and it may be that file.")
                          .arg(namedFile))
            + QStringLiteral(" Check the file names, then scan again.");
    case AroundMissing::CuesOnMissingCopy: {
        const QString entry = library.empty() ? QStringLiteral("its entry")
                                              : QStringLiteral("its entry in %1").arg(formatLabel(library));
        return gone
            + (same ? QStringLiteral(", and %1 has cues the copy that plays lacks.").arg(entry)
                    : QStringLiteral(". Nor is %1, and %2 has cues the copy that plays lacks.").arg(namedFile, entry))
            + QStringLiteral(" Without the file they cannot be lined up with it. Put the file back, or remove those "
                             "cues from that entry, then scan again.");
    }
    case AroundMissing::LooksWide:
        return gone
            + (same ? QStringLiteral(", and neither are the other files of its folder, or at least half of the library.")
                    : QStringLiteral(". Nor is %1, and neither are the other files of its folder, or at least half of "
                                     "the library.")
                          .arg(namedFile))
            + QStringLiteral(" That looks more like a stick that is not all there, or a folder name read in another "
                             "spelling, than deleted songs. Check the stick, then scan again.");
    case AroundMissing::LibraryUnread:
        return gone + QStringLiteral(", and a library on the stick could not be read, so that copy's entry there "
                                     "could not be taken out. Check the stick, then scan again.");
    }
    return {};
}

infrastructure::onelibrary::KeptRowInPlus
keptRowInPlusFor(const domain::DuplicateCleanupPlan &plan, const std::string &format, const std::string &pagePath,
                 const std::function<infrastructure::onelibrary::OneLibraryCueWriter &(const std::string &)> &plus)
{
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    if (plan.survivor.filePath.empty() || !writesToCatalog(plan)) {
        return Kept::NoWork;
    }
    // OneLibrary written as a catalog, on its own page or beside another:
    // the removal goes by row id onto the kept copy's row, which an earlier
    // change of the same save may have taken out.
    std::string keptId;
    bool byId = format == "onelibrary";
    if (byId) {
        keptId = domain::rowIdIn(plan.survivor, format);
    } else {
        for (const auto &catalog : domain::catalogsWrittenBy(plan)) {
            const auto targets = domain::writeTargetsFor(plan, catalog);
            if (catalog == "onelibrary" && !domain::hasNoWork(targets)) {
                byId = true;
                keptId = targets.survivorSourceId;
            }
        }
    }
    // A kept copy with no row there at all is apply()'s own refusal, which
    // says that a library would lose the song.
    if (byId && keptId.empty()) {
        return Kept::NoWork;
    }
    // Where apply() takes a removed copy's row out of OneLibrary by path: a
    // rekordbox page, a plan that writes a catalog, a kept copy with a path,
    // and OneLibrary not written as a catalog of its own.
    if (!byId && format != "rekordbox") {
        return Kept::NoWork;
    }
    const std::string pioneerRoot = format == "onelibrary" || format == "rekordbox"
        ? pagePath
        : infrastructure::catalogPathFor("onelibrary", pagePath);
    if (pioneerRoot.empty() || !infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot)) {
        return Kept::NoWork;
    }
    if (!keptId.empty()) {
        try {
            return plus(pioneerRoot).hasContentRow(std::stoll(keptId)) ? Kept::Fine : Kept::NotListed;
        } catch (const std::exception &) {
            return Kept::CannotTell;  // the database did not open, or the id is no number
        }
    }
    for (const auto &removed : plan.toRemove) {
        if (removed.isUnreferenced || removed.filePath.empty() || domain::rowIdsIn(removed, format).empty()) {
            continue;
        }
        Kept answer = Kept::CannotTell;
        try {
            answer = plus(pioneerRoot).keptRowFor(removed.filePath, plan.survivor.filePath);
        } catch (const std::exception &) {
            // The database did not open.
        }
        if (keptRowInPlusHolds(answer)) {
            return answer;
        }
    }
    return Kept::Fine;
}

std::vector<BackupTarget> CleanupGroupChange::filesToBackup(SaveContext &ctx) const
{
    if (!writesToCatalog(m_plan)) {
        return {};
    }
    std::vector<BackupTarget> targets;
    auto declare = [&](const std::string &format, const std::string &survivorSourceId, const QString &root) {
        for (const auto &file : filesWrittenFor(scopeFor(m_plan, format), {format, survivorSourceId}, root, ctx)) {
            targets.push_back({file, "duplicate-file-cleanup"});
        }
    };

    declare(m_format.toStdString(), domain::rowIdIn(m_plan.survivor, m_format.toStdString()), m_path);

    // Every OTHER catalog this plan writes, declared here because a save
    // must back up everything it will overwrite before it overwrites any
    // of it -- and apply() below removes the doomed rows from each of
    // them. Keyed per format on purpose: filesWrittenFor takes a
    // (format, sourceId) pair because a sourceId is not unique across
    // catalogs, and this decides which file gets overwritten. Passing
    // m_format's survivor id while naming another catalog's root would
    // back up one file while the save overwrote a different one.
    //
    // A catalog whose path cannot be found on this stick is skipped
    // rather than guessed at: apply() refuses such a plan outright, so
    // nothing is written there and nothing needs restoring. Guessing a
    // path here is the failure filesWrittenFor's own comment warns about.
    for (const auto &format : domain::catalogsWrittenBy(m_plan)) {
        if (format == m_format.toStdString()) {
            continue;
        }
        const auto targets_ = domain::writeTargetsFor(m_plan, format);
        if (domain::hasNoWork(targets_) || targets_.survivorSourceId.empty()) {
            continue;
        }
        const std::string path = infrastructure::catalogPathFor(format, m_path.toStdString());
        if (path.empty()) {
            continue;
        }
        declare(format, targets_.survivorSourceId, QString::fromStdString(path));
    }
    // The My Tags players find by export.pdb's ids (#625).
    if (const auto rows = domain::writeTargetsFor(m_plan, "rekordbox");
        !rows.doomedSourceIds.empty() && !rows.survivorSourceId.empty()) {
        const std::string root = m_format == QLatin1String("rekordbox")
            ? m_path.toStdString()
            : infrastructure::catalogPathFor("rekordbox", m_path.toStdString());
        if (const auto tags = root.empty() ? std::nullopt : tagFileToBackup(ctx, root, rows.doomedSourceIds)) {
            targets.push_back({*tags, "duplicate-file-cleanup"});
        }
    }
    // Where the survivor's cues were first (#192), when a catalog's row of
    // it gets the merged cues: one record for the file, whichever catalog.
    for (const auto &format : domain::catalogsWrittenBy(m_plan)) {
        if (!domain::catalogNeedsMergedCues(m_plan, format)) {
            continue;
        }
        const std::string path = format == m_format.toStdString()
            ? m_path.toStdString()
            : infrastructure::catalogPathFor(format, m_path.toStdString());
        domain::Track row = m_plan.survivor;
        row.format = format;
        if (auto origins = path.empty() ? std::nullopt : cueOriginsBackupTarget(path, row, "duplicate-file-cleanup")) {
            const bool declared = std::any_of(targets.begin(), targets.end(),
                                              [&](const BackupTarget &t) { return t.file == origins->file; });
            if (!declared) {
                targets.push_back(*origins);
            }
        }
    }
    return targets;
}

bool unfoldedWithOneLibraryUnsure(const domain::DuplicateCleanupPlan &plan, const QString &format,
                                  const QString &path)
{
    // An unfolded plan holds the browsed format's rows only, with
    // OneLibrary's rating and comment left out, yet the save writes the
    // kept copy's OneLibrary row and takes the others out of it by path. A
    // file no catalog lists has no rows to fold, and no row to be unsure
    // of: a group of those alone is not this case.
    const auto folded = [](const domain::Track &copy) { return !copy.catalogRows.empty(); };
    const auto listed = [](const domain::Track &copy) { return !copy.isUnreferenced; };
    return !folded(plan.survivor) && std::none_of(plan.toRemove.begin(), plan.toRemove.end(), folded)
        && (listed(plan.survivor) || std::any_of(plan.toRemove.begin(), plan.toRemove.end(), listed))
        && (format == QLatin1String("rekordbox") || format == QLatin1String("onelibrary"))
        && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(path.toStdString());
}

void CleanupGroupChange::beforeSave(SaveContext &ctx)
{
    m_changedSinceStaged.clear();
    // The names too, before the first write of the save: each folder is listed
    // once for all its groups (#477).
    m_nameInDoubt = nameInDoubtOf(m_plan, ctx.sharedForWholeSave<infrastructure::NameListings>(
                                              "cleanup-names", [] { return std::make_unique<infrastructure::NameListings>(); }));
    // Every row of each copy, in each catalog it is listed in: a copy
    // folded from rekordbox and Engine is two rows, and a player that set a
    // cue or a rating on it set it in one of them. The kept copy is
    // written in every catalog and each removed one taken out of every
    // catalog, so a row that changed in any of them is lost by either. A
    // stray file has no row: nothing of it is read back.
    const auto pathOf = [&](const std::string &format) {
        return format == m_format.toStdString() ? m_path.toStdString()
                                                : infrastructure::catalogPathFor(format, m_path.toStdString());
    };
    const auto check = [&](const domain::Track &copy) {
        if (copy.isUnreferenced) {
            return;
        }
        for (RowSinceStaged &row : everyRowSinceStaged(ctx, copy, pathOf, {.rating = true, .comment = true})) {
            m_changedSinceStaged.push_back(std::move(row));
        }
    };
    // Unsure means conflict: see unfoldedWithOneLibraryUnsure().
    // Named by the library the scan could not read; OneLibrary, whose
    // rating and comment the plan lacks, when none is known.
    if (unfoldedWithOneLibraryUnsure(m_plan, m_format, m_path)) {
        const std::vector<std::string> unread =
            m_librariesUnread.empty() ? std::vector<std::string>{"onelibrary"} : m_librariesUnread;
        for (const std::string &format : unread) {
            domain::Track row = m_plan.survivor;
            row.format = format;
            m_changedSinceStaged.push_back({std::move(row), SinceStaged::Unreadable, QStringLiteral("rating and comment")});
        }
        return;
    }
    check(m_plan.survivor);
    for (const auto &doomed : m_plan.toRemove) {
        check(doomed);
    }
}

ChangeOutcome CleanupGroupChange::apply(SaveContext &ctx)
{
    const auto &plan = m_plan;

    // Looked at again, before anything of the group is recorded or written:
    // the file may have gone since the scan (#434).
    const KeptCopyFile kept = m_nameInDoubt.empty() ? keptCopyOnStick(plan) : KeptCopyFile::NameInDoubt;
    m_keptFileHeld = kept != KeptCopyFile::Fine;
    m_keptRowHeld = false;
    m_keptFilesDamaged = false;
    if (m_keptFileHeld) {
        const QString title = QString::fromStdString(
            plan.survivor.title.empty() ? plan.survivor.filename : plan.survivor.title);
        if (kept == KeptCopyFile::NameInDoubt) {
            ctx.addSummaryNote(QStringLiteral("\"%1\" was left as it was, so none of its copies was removed. %2.")
                                   .arg(title, QString::fromStdString(m_nameInDoubt)));
            ctx.log().record("cleanup: left the group alone, " + m_nameInDoubt);
            return ChangeOutcome::leaveAlone();
        }
        if (kept == KeptCopyFile::MissingCameBack) {
            ctx.addSummaryNote(QStringLiteral("\"%1\" was left as it was: the file of a copy that was missing when it "
                                              "was chosen is on the stick again, or could not be looked at, so none "
                                              "of its copies was removed. Scan again.")
                                   .arg(title));
            ctx.log().record("cleanup: left the group alone, a file planned as missing is there now or cannot be "
                             "looked at, kept copy " + plan.survivor.filePath);
            return ChangeOutcome::leaveAlone();
        }
        ctx.addSummaryNote(
            (kept == KeptCopyFile::Missing
                 ? QStringLiteral("\"%1\" was left as it was: the file of the copy that would be kept is not on the "
                                  "stick, so none of its copies was removed. Deal with the missing file in Library "
                                  "Health, then scan again.")
                 : QStringLiteral("\"%1\" was left as it was: the file of the copy that would be kept could not be "
                                  "read from the stick, so none of its copies was removed. Check the stick, then scan "
                                  "again."))
                .arg(title));
        ctx.log().record("cleanup: left the group alone, the kept copy's file "
                         + std::string(kept == KeptCopyFile::Missing ? "is not there: " : "could not be read: ")
                         + plan.survivor.filePath);
        return ChangeOutcome::leaveAlone();
    }

    // A copy of the group changed on the stick since it was chosen (#424):
    // the kept one would be written with cues that leave out what changed,
    // or a removed one would take what changed with it. The whole group is
    // left alone, before anything of it is recorded, written or removed,
    // and each such copy is named.
    // One note per copy and reason, naming the libraries: rekordbox and
    // OneLibrary share one analysis file, so a single cue a player set
    // there is found in both rows.
    if (!m_changedSinceStaged.empty()) {
        struct Said
        {
            const RowSinceStaged *first = nullptr;
            QStringList libraries;
        };
        std::vector<Said> said;
        for (const RowSinceStaged &changed : m_changedSinceStaged) {
            const auto same = std::find_if(said.begin(), said.end(), [&](const Said &s) {
                return s.first->row.filePath == changed.row.filePath && s.first->since == changed.since
                       && s.first->what == changed.what;
            });
            // A damaged file is named as the writers name it.
            const QString library = changed.since == SinceStaged::Damaged ? formatLabel(changed.row.format)
                                                                          : libraryNameOf(changed.row.format);
            if (same == said.end()) {
                said.push_back({&changed, {library}});
            } else if (!same->libraries.contains(library)) {
                same->libraries << library;
            }
        }
        for (const Said &s : said) {
            const QString in = s.libraries.size() > 1
                                   ? s.libraries.mid(0, s.libraries.size() - 1).join(QStringLiteral(", "))
                                         + QStringLiteral(" and ") + s.libraries.last()
                                   : s.libraries.first();
            if (s.first->since == SinceStaged::Damaged) {
                const RowSinceStaged &d = *s.first;
                ctx.addSummaryNote(damagedCueFilesNote(
                    d.row.title.empty() ? d.row.filename : d.row.title, in,
                    QStringLiteral("Its group was left as it was, so none of its copies was removed.")));
                ctx.log().record("cleanup: left the group of \"" + d.row.filePath + "\" alone: its analysis file for "
                                 "cues on " + in.toStdString() + " is damaged or empty");
                continue;
            }
            noteChangedSinceStaged(ctx, s.first->row, s.first->since,
                                   s.first->what + QStringLiteral(" in ") + in, "cleanup");
        }
        const bool allRead = std::all_of(m_changedSinceStaged.begin(), m_changedSinceStaged.end(),
                                         [](const RowSinceStaged &row) { return row.since == SinceStaged::Changed; });
        return ChangeOutcome::leaveAlone(allRead ? LeftAloneReason::ChangedSinceStaged : LeftAloneReason::Other);
    }

    // Decided for EVERY catalog before ANY of them is written. A collapsed
    // file carries one row per catalog and removing it means removing all
    // of them; a save that wrote the catalogs it could and then hit one it
    // could not would leave the library in exactly the split state this
    // feature exists to prevent. So the whole plan is checked first and
    // refused whole.
    //
    // Two ways a catalog is unwritable, and they are different failures:
    // the survivor has no row there to repoint the removed rows'
    // playlists at (canWriteWholeCatalog, the writer-side view of
    // DuplicateCleanupPlan::wouldStrandAFormat), or the catalog names a
    // file this stick does not have. The second is not hypothetical --
    // catalogPathFor() checks existence rather than deriving a path and
    // hoping, because handing a writer a path to a database that is not
    // there has it create one.
    std::vector<std::pair<std::string, QString>> catalogsToWrite;  // format -> its path
    for (const auto &format : domain::catalogsWrittenBy(plan)) {
        const auto targets = domain::writeTargetsFor(plan, format);
        if (!domain::canWriteWholeCatalog(targets)) {
            return ChangeOutcome::failure(
                QStringLiteral("\"%1\" has a %2 row to remove but no %2 row to keep, so removing it "
                                "would take the track out of that catalog entirely. Nothing was written.")
                    .arg(QString::fromStdString(plan.survivor.title), QString::fromStdString(format)));
        }
        if (domain::hasNoWork(targets)) {
            continue;
        }
        const QString path = format == m_format.toStdString()
            ? m_path
            : QString::fromStdString(infrastructure::catalogPathFor(format, m_path.toStdString()));
        if (path.isEmpty()) {
            return ChangeOutcome::failure(
                QStringLiteral("\"%1\" has a %2 row to remove, but this stick has no %2 catalog to "
                                "remove it from. Nothing was written.")
                    .arg(QString::fromStdString(plan.survivor.title), QString::fromStdString(format)));
        }
        catalogsToWrite.push_back({format, path});
    }

    // A plan that writes to no catalog is one or more manifest lines and
    // nothing else, so it deliberately opens no write session: the
    // manifest is append-per-call precisely so it needs none.
    // The manifest is appended to, never backed up; a failed change's lines
    // come out again with the rest of it.
    ctx.protectForThisChange(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(pathFromQString(m_path).parent_path())));

    if (!writesToCatalog(plan)) {
        infrastructure::cleanup::PendingDeletionManifest manifest(
            pathToUtf8(infrastructure::paths::stickPendingDeletions(pathFromQString(m_path).parent_path())),
            pathToUtf8(pathFromQString(m_path).parent_path()));
        recordStrayFilesForDeletion(manifest, plan, m_format.toStdString(), ctx.log());
        return ChangeOutcome::success();
    }

    // Row ids in the page's own format. A collapsed file's representative
    // row is whichever catalog was read first (rekordbox before Engine),
    // so plan.survivor.sourceId can be a rekordbox id while this change
    // writes Engine; ids are dense from 1 in both, and the wrong one
    // lands on an unrelated track. Every write below goes through this.
    const std::string primaryFormat = m_format.toStdString();
    const std::string survivorId = domain::rowIdIn(plan.survivor, primaryFormat);
    if (survivorId.empty()) {
        return ChangeOutcome::failure(QString("The kept copy has no %1 row to write to; rescan and try again.")
                                          .arg(m_format));
    }
    auto idIn = [&](const std::string &baseSourceId) -> std::string {
        for (const auto &t : plan.group.tracks) {
            if (t.sourceId == baseSourceId) {
                return domain::rowIdIn(t, primaryFormat);
            }
        }
        return {};
    };
    // A field donor with no row in this format (a copy read from another
    // catalog, or a stray whose sourceId is a file path) cannot be read
    // by this format's writer. Refuse up front rather than let a
    // std::stoul("") abort the change after the cues were already merged.
    for (const std::string *donor : {&plan.keyDonorSourceId, &plan.bpmDonorSourceId, &plan.artworkDonorSourceId}) {
        if (!donor->empty() && idIn(*donor).empty()) {
            return ChangeOutcome::failure(QString("A copy this group would take fields from has no %1 row; rescan and try again.")
                                              .arg(m_format));
        }
    }

    // A damaged analysis file of the kept copy, in any catalog that gets
    // the merged cues, would make the writer throw and fail the whole
    // save: the group is left alone, before anything of it is recorded,
    // written or removed, so no copy goes while the cues it gives the kept
    // one cannot land (cueFilesDamaged()). Its files were backed up
    // already, with every change's filesToBackup(), before the first
    // change applied.
    for (const auto &[catalogFormat, catalogPath] : catalogsToWrite) {
        if (!domain::catalogNeedsMergedCues(plan, catalogFormat)) {
            continue;
        }
        const std::string rowId =
            catalogFormat == primaryFormat ? survivorId : domain::writeTargetsFor(plan, catalogFormat).survivorSourceId;
        if (!rowId.empty() && cueFilesDamaged(ctx, catalogFormat, catalogPath, rowId)) {
            noteDamagedCueFiles(ctx, plan.survivor.title.empty() ? plan.survivor.filename : plan.survivor.title,
                                catalogFormat, rowId, "cleanup",
                                QStringLiteral("Its group was left as it was, so none of its copies was removed."));
            m_keptFilesDamaged = true;
            return ChangeOutcome::leaveAlone();
        }
    }

    // OneLibrary's row of the copy being kept, asked before anything of the
    // group is recorded or written (#444): one that is missing, belongs to
    // another file or cannot be read leaves the group alone, and the rest of
    // the save goes on. Removing a copy's row there would move its playlist
    // entries onto that row. The writer refuses it too, but by then this
    // group has written and the whole save goes back.
    if (const auto plus = keptRowInPlusFor(plan, primaryFormat, m_path.toStdString(),
                                           [&](const std::string &root) -> infrastructure::onelibrary::OneLibraryCueWriter & {
                                               return sharedOneLibraryWriter(ctx, root);
                                           });
        keptRowInPlusHolds(plus)) {
        noteKeptRowInPlusHeld(ctx, plan.survivor.title.empty() ? plan.survivor.filename : plan.survivor.title, plus,
                              QStringLiteral("the others"), "cleanup");
        m_keptRowHeld = true;
        return ChangeOutcome::leaveAlone();
    }

    if (domain::cueSourceUntold(plan.survivor)) {
        ctx.log().record("cleanup: could not tell whether the export.pdb and OneLibrary rows of \"" + plan.survivor.filePath
                         + "\" name one analysis file, so each library's cues were merged on their own (#466)");
    }
    for (const auto &[k, cue] : domain::oneLibraryCuesLostToOwnPdb(plan)) {
        ctx.log().record("cleanup: the OneLibrary hot cue on pad " + std::to_string(cue.hotCueNumber) + " at "
                         + std::to_string(static_cast<long long>(cue.positionMs)) + " ms of removed copy \""
                         + plan.toRemove[k].filePath + "\" was not merged: its export.pdb row holds that pad with "
                         + "another cue, which the kept copy's one cue list takes (#466)");
    }

    std::string key = "cleanup:" + primaryFormat;
    std::unordered_map<std::string, std::string> oneLibrarySourceIdToPath;
    if (m_format == "onelibrary") {
        // Keyed by the ids the writes below use.
        oneLibrarySourceIdToPath[survivorId] = plan.survivor.filePath;
        for (const auto &doomed : plan.toRemove) {
            oneLibrarySourceIdToPath[domain::rowIdIn(doomed, primaryFormat)] = doomed.filePath;
        }
        key += ":" + survivorId;
    }
    CleanupWriterContext &w = ctx.shared<CleanupWriterContext>(key, [&]() {
        return std::make_unique<CleanupWriterContext>(m_format, m_path, m_itemCountHint, ctx,
                                                      oneLibrarySourceIdToPath);
    });
    CleanupFormatContext &fc = w.context;

    // When the plan carries a OneLibrary row of its own, the loop at the
    // end of this function writes that catalog properly -- by row id,
    // with its own backup and session. The mirrors below would then
    // write it a SECOND time, by path, outside that session. ("Mirrors",
    // not "best-effort mirrors": the merged-cue one fails the change
    // now, the others still do not.)
    // They exist for the uncollapsed case, where nothing else touches
    // OneLibrary at all and leaving its row behind orphans it. Once it is
    // a catalog in its own right, mirroring it is not a safety net, it is
    // a duplicate write to a file another session already owns.
    const bool oneLibraryWrittenAsCatalog =
        std::any_of(catalogsToWrite.begin(), catalogsToWrite.end(),
                    [](const std::pair<std::string, QString> &entry) { return entry.first == "onelibrary"; });
    application::OperationLog &log = ctx.log();
    const QString &format = m_format;

    // Fallback for anything filesToBackup() did not declare, resolved the
    // same way so it cannot disagree with it -- and so it costs no second
    // export.pdb parse.
    for (const auto &f :
         filesWrittenFor(scopeFor(plan, primaryFormat), {primaryFormat, survivorId}, m_path, ctx)) {
        ctx.backupOnce(f, "duplicate-file-cleanup");
    }
    for (const auto &[catalogFormat, catalogPath] : catalogsToWrite) {
        if (catalogFormat != "rekordbox") {
            continue;
        }
        const auto rows = domain::writeTargetsFor(plan, catalogFormat);
        std::vector<std::pair<std::string, std::string>> removedToKept;
        for (const std::string &doomedId : rows.doomedSourceIds) {
            removedToKept.emplace_back(doomedId, rows.survivorSourceId);
        }
        moveTagLinksAtTheEnd(ctx, catalogPath.toStdString(), removedToKept, "duplicate-file-cleanup");
    }

    // sourceId -> filePath among this group's own tracks -- only
    // OneLibrary's propagateMissingFieldsForPath() below needs this
    // (it identifies tracks by path, not sourceId, same reason
    // OneLibraryCueWriter's class comment gives).
    auto findTrackFilePath = [&plan](const std::string &sourceId) -> std::string {
        for (const auto &t : plan.group.tracks) {
            if (t.sourceId == sourceId) {
                return t.filePath;
            }
        }
        return {};
    };

    // Each other catalog's writers, made once a save for the survivor
    // (the record below reads Engine's cues through its writer, the loop
    // at the end writes through them).
    const auto secondaryContext = [&](const std::string &secondaryFormat, const QString &secondaryPath,
                                      const domain::CatalogWriteTargets &targets) -> CleanupWriterContext & {
        const QString qFormat = QString::fromStdString(secondaryFormat);
        std::unordered_map<std::string, std::string> secondaryIdToPath;
        std::string secondaryKey = "cleanup:" + secondaryFormat;
        if (secondaryFormat == "onelibrary") {
            secondaryIdToPath[targets.survivorSourceId] = plan.survivor.filePath;
            for (const auto &doomed : plan.toRemove) {
                // The same id the removal below is issued with; keyed by
                // the base sourceId this map never matched on a
                // collapsed file.
                secondaryIdToPath[domain::rowIdIn(doomed, "onelibrary")] = doomed.filePath;
            }
            secondaryKey += ":" + targets.survivorSourceId;
        }
        return ctx.shared<CleanupWriterContext>(secondaryKey, [&]() {
            return std::make_unique<CleanupWriterContext>(qFormat, secondaryPath, m_itemCountHint, ctx,
                                                          secondaryIdToPath);
        });
    };

    const auto cueWriterFor = [&](const std::string &catalogFormat,
                                  const QString &catalogPath) -> application::CueWriter * {
        return catalogFormat == primaryFormat
            ? fc.cueWriter.get()
            : secondaryContext(catalogFormat, catalogPath, domain::writeTargetsFor(plan, catalogFormat))
                  .context.cueWriter.get();
    };

    // The merged cues are the kept row's own and those of the copies that
    // go. Read at a guess, a copy's could have been dropped as the
    // survivor's own, and the copy goes: so the cues compared are asked
    // about, not only those written (#433). A copy that gives none, because
    // the survivor has them already or the two could not be lined up, is not.
    for (const auto &[catalogFormat, catalogPath] : catalogsToWrite) {
        if (!domain::catalogNeedsMergedCues(plan, catalogFormat)) {
            continue;
        }
        const auto ask = [&](const domain::Track &track) {
            requirePlacedCues(ctx, catalogPath.toStdString(), track, track.cues);
            for (const domain::CatalogRowRef &row : track.catalogRows) {
                requirePlacedCues(ctx, catalogPath.toStdString(), track, row.cues);
            }
        };
        ask(plan.survivor);
        for (std::size_t i = 0; i < plan.toRemove.size(); ++i) {
            if (domain::removedCopyGivesCues(plan, i, catalogFormat)) {
                ask(plan.toRemove[i]);
            }
        }
    }

    // Where the survivor's cues were first (#192), in every catalog whose
    // row gets the merged cues, recorded before anything of the group is
    // written: all of its lines or none. A record that cannot be written
    // leaves the whole group alone.
    for (const auto &[catalogFormat, catalogPath] : catalogsToWrite) {
        if (!domain::catalogNeedsMergedCues(plan, catalogFormat)) {
            continue;
        }
        const bool primary = catalogFormat == primaryFormat;
        const std::string rowId = primary ? survivorId : domain::writeTargetsFor(plan, catalogFormat).survivorSourceId;
        domain::Track row = plan.survivor;
        if (row.format != catalogFormat) {
            // The plan's row is another catalog's (a collapsed file): this
            // catalog's row of the same file, whose analysis file the
            // record reads from the catalog (recordCueWrite()).
            row.format = catalogFormat;
            row.analysisFile.clear();
        }
        row.sourceId = rowId;
        application::CueWriter *writer = nullptr;
        try {
            writer = cueWriterFor(catalogFormat, catalogPath);
            recordCueWrite(ctx, catalogPath.toStdString(), row, domain::mergedCuesFor(plan, catalogFormat), "cleanup",
                           dynamic_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(writer));
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            throw;  // the save's own answer for a damaged row (save_loop.cpp)
        } catch (const std::exception &e) {
            sayOriginsNotRecorded(ctx, "cleanup", row, e);
            return ChangeOutcome::skip();
        }
    }

    // This catalog's own answer: the page's format. The save declared
    // its backups on the any-catalog one, so skipping here writes less
    // than was declared, never more.
    if (domain::catalogNeedsMergedCues(plan, primaryFormat)) {
        const std::vector<domain::CuePoint> forThisCatalog = domain::mergedCuesFor(plan, primaryFormat);
        fc.cueWriter->writeHotCues(survivorId, forThisCatalog);
        w.session.noteItemApplied();
        if (primaryFormat != "engine") {
            recordCuesLeftOut(ctx, plan.survivor.filePath, survivorId, forThisCatalog);
        }
        log.record("cleanup: wrote merged cues onto survivor track id=" + survivorId);

        // Device Library Plus, with ITS payload, not this one's.
        //
        // writeCuesForPath() replaces a row's whole set, exactly like
        // writeHotCues(), so handing it the rekordbox row's cues wipes
        // any cue exportLibrary.db holds that export.pdb does not. That
        // is a real difference on real sticks and it is not this
        // change's to settle.
        //
        // Which leaves this block doing nothing on most collapsed plans,
        // and that is correct rather than a gap: when a doomed copy has
        // a OneLibrary row, that format is in catalogsToWrite and the
        // per-catalog loop below writes it properly, by row id and in
        // its own session (oneLibraryWrittenAsCatalog). When no doomed
        // copy has one, nothing is leaving Device Library Plus and it
        // needs no write. What is left for this block is the uncollapsed
        // plan, where there are no per-catalog rows at all and
        // mergedCuesFor() gives back the whole merged set, which is what
        // this always wrote.
        //
        // The limit, said out loud: a collapsed survivor with no
        // OneLibrary row (its catalog was not scanned) gets no mirror
        // write, so export.pdb gains cues that exportLibrary.db does
        // not. Nothing is lost, and the two halves were already free to
        // disagree; reconciling them is Library Health's and Sync's job,
        // and guessing here would mean writing a set over a row this
        // plan never read.
        // This is the block the retired convention named itself after --
        // "best-effort mirror, same convention as Clean Up's own
        // survivor-cue mirror block" -- and it did exactly what the
        // changes quoting it did: wrote the merged cues into
        // DeviceLibrary, logged a failed Device Library Plus write, and
        // reported success. The cues the doomed copies held then reached
        // one catalog only, and a player reading the other showed the
        // survivor without them, with the doomed copies gone. See
        // mirrorCuesToSharingRowsOrExplain(), which is where a failed mirror is
        // decided for every change, and which asks hasTrackAtPath()
        // first so a track Device Library Plus does not list stays a
        // non-event rather than becoming a refusal.
        const std::vector<domain::CuePoint> forTheMirror = domain::mergedCuesFor(plan, "onelibrary");
        if (domain::catalogNeedsMergedCues(plan, "onelibrary") && !fc.pioneerRoot.empty()
            && !plan.survivor.filePath.empty()
            && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(fc.pioneerRoot) && !oneLibraryWrittenAsCatalog) {
            auto &mirror = sharedOneLibraryWriter(ctx, fc.pioneerRoot);
            const infrastructure::onelibrary::NamesForNewCues names(&mirror);
            const QString failed =
                mirrorCuesToSharingRowsOrExplain(mirror, plan.survivor.filePath,
                                                 deviceLibraryCueFiles(ctx, m_path, survivorId), forTheMirror, ctx, "cleanup",
                                    QStringLiteral("write the merged cues onto \"%1\"")
                                        .arg(QString::fromStdString(plan.survivor.title)));
            if (!failed.isEmpty()) {
                return ChangeOutcome::failure(failed);
            }
        }
    }

    // Fills in the survivor's missing bpm/key/artwork from whichever
    // other copy in the group has each (see domain::DuplicateCleanupPlan's
    // own comment on why this is a per-field "fill a gap", not a merge).
    // No write here is best-effort, the Device Library Plus mirror of a
    // rekordbox write below included: a failure fails this change. The
    // one tolerated case is a file Device Library Plus does not list at
    // all, which is not a disagreement (see the OneLibraryRowMissing
    // catch below).
    // Play history goes to the page's own catalog only in a form that
    // catalog keeps: a play count in rekordbox and OneLibrary, a
    // last-played time in Engine. Entering the rekordbox branch for a
    // last-played time alone opened a pdb writer with nothing to write,
    // and its commit() refuses that -- failing a save that had worked.
    // The other catalogs get theirs in the per-catalog loop below.
    const bool primaryTakesPlayCount = plan.playCountForSurvivor.has_value() && format != "engine";
    const bool primaryTakesLastPlayed = plan.lastPlayedAtForSurvivor.has_value() && format == "engine";
    if (plan.bpmForSurvivor || plan.keyForSurvivor || plan.artworkPathForSurvivor || primaryTakesPlayCount
        || primaryTakesLastPlayed) {
        if (format == "rekordbox") {
            std::string pdbPath = w.effectiveRoot + "/rekordbox/export.pdb";
            infrastructure::rekordbox::PdbRowWriter fieldWriter(pdbPath);
            uint32_t survivorRow = static_cast<uint32_t>(std::stoul(survivorId));
            // Each field only where the kept row still has none: an earlier
            // change of this save may have given it one.
            std::size_t edits = 0;
            if (plan.keyForSurvivor) {
                edits += fieldWriter.copyTrackFieldsIfMissing(
                    static_cast<uint32_t>(std::stoul(idIn(plan.keyDonorSourceId))), survivorRow, true, false, false);
            }
            if (plan.bpmForSurvivor) {
                edits += fieldWriter.copyTrackFieldsIfMissing(
                    static_cast<uint32_t>(std::stoul(idIn(plan.bpmDonorSourceId))), survivorRow, false, true, false);
            }
            if (plan.artworkPathForSurvivor) {
                edits += fieldWriter.copyTrackFieldsIfMissing(
                    static_cast<uint32_t>(std::stoul(idIn(plan.artworkDonorSourceId))), survivorRow, false, false, true);
            }
            // Merged, not filled: the copies' counts added up. See
            // DuplicateCleanupPlan::playCountForSurvivor.
            if (plan.playCountForSurvivor) {
                if (fieldWriter.setTrackPlayCount(survivorRow, *plan.playCountForSurvivor)) {
                    ++edits;
                } else {
                    log.record("cleanup: no rekordbox row id=" + survivorId + " to merge the play count onto");
                }
            }
            // A writer with no edit refuses to commit: nothing left to fill
            // is no failure.
            if (edits == 0) {
                log.record("cleanup: the rekordbox survivor row id=" + survivorId
                           + " had every field the plan would fill already");
            } else {
                if (!fieldWriter.commit()) {
                    return ChangeOutcome::failure(QString::fromStdString(fieldWriter.notWrittenText()));
                }
                w.session.noteItemApplied();
                log.record("cleanup: propagated missing bpm/key/artwork onto survivor track id=" + survivorId);
            }
        } else if (format == "engine") {
            // Artwork is deliberately not offered here -- Engine track
            // artwork isn't writable through libdjinterop today, see
            // propagateMissingFields()'s own doc comment. cueWriter is
            // always this concrete type for format == "engine".
            auto *engineCueWriter =
                static_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(fc.cueWriter.get());
            engineCueWriter->propagateMissingFields(survivorId, plan.bpmForSurvivor, plan.keyForSurvivor);
            // Engine keeps no play count, only when a track was last played.
            if (plan.lastPlayedAtForSurvivor) {
                engineCueWriter->setLastPlayedAt(survivorId, *plan.lastPlayedAtForSurvivor);
            }
            // Counted only for what was written: a cover planned here alone
            // (which the planner no longer does for Engine) is not a write.
            if (plan.bpmForSurvivor || plan.keyForSurvivor || plan.lastPlayedAtForSurvivor) {
                w.session.noteItemApplied();
                log.record("cleanup: propagated missing bpm/key onto survivor track id=" + survivorId);
            }
            if (plan.artworkPathForSurvivor) {
                log.record("cleanup: no cover written onto Engine survivor track id=" + survivorId
                           + ": Engine covers are not propagated");
            }
        } else if (format == "onelibrary") {
            auto &fieldWriter = sharedOneLibraryWriter(ctx, w.effectiveRoot, w.realStickRootForOneLib);
            if (plan.keyForSurvivor) {
                std::string donorPath = findTrackFilePath(plan.keyDonorSourceId);
                if (!donorPath.empty() && !plan.survivor.filePath.empty()) {
                    fieldWriter.propagateMissingFieldsForPath(donorPath, plan.survivor.filePath, false, true, false);
                }
            }
            if (plan.bpmForSurvivor) {
                std::string donorPath = findTrackFilePath(plan.bpmDonorSourceId);
                if (!donorPath.empty() && !plan.survivor.filePath.empty()) {
                    fieldWriter.propagateMissingFieldsForPath(donorPath, plan.survivor.filePath, true, false, false);
                }
            }
            if (plan.artworkPathForSurvivor) {
                std::string donorPath = findTrackFilePath(plan.artworkDonorSourceId);
                if (!donorPath.empty() && !plan.survivor.filePath.empty()) {
                    fieldWriter.propagateMissingFieldsForPath(donorPath, plan.survivor.filePath, false, false, true);
                }
            }
            if (plan.playCountForSurvivor && !plan.survivor.filePath.empty()) {
                fieldWriter.writePlayCountForPath(plan.survivor.filePath, *plan.playCountForSurvivor);
            }
            w.session.noteItemApplied();
            log.record("cleanup: propagated missing bpm/key/artwork onto survivor track id=" + survivorId);
        }

        // Best-effort mirror onto OneLibrary too -- only reachable when
        // this format is rekordbox (format == "onelibrary" already wrote
        // OneLibrary directly above, as the primary write).
        if (format == "rekordbox" && !fc.pioneerRoot.empty() && !plan.survivor.filePath.empty()
            && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(fc.pioneerRoot) && !oneLibraryWrittenAsCatalog) {
            try {
                auto &oneLibFieldWriter = sharedOneLibraryWriter(ctx, fc.pioneerRoot);
                if (plan.keyForSurvivor) {
                    std::string donorPath = findTrackFilePath(plan.keyDonorSourceId);
                    if (!donorPath.empty()) {
                        oneLibFieldWriter.propagateMissingFieldsForPath(donorPath, plan.survivor.filePath, false, true,
                                                                        false);
                    }
                }
                if (plan.bpmForSurvivor) {
                    std::string donorPath = findTrackFilePath(plan.bpmDonorSourceId);
                    if (!donorPath.empty()) {
                        oneLibFieldWriter.propagateMissingFieldsForPath(donorPath, plan.survivor.filePath, true, false,
                                                                        false);
                    }
                }
                if (plan.artworkPathForSurvivor) {
                    std::string donorPath = findTrackFilePath(plan.artworkDonorSourceId);
                    if (!donorPath.empty()) {
                        oneLibFieldWriter.propagateMissingFieldsForPath(donorPath, plan.survivor.filePath, false, false,
                                                                        true);
                    }
                }
                if (plan.playCountForSurvivor) {
                    oneLibFieldWriter.writePlayCountForPath(plan.survivor.filePath, *plan.playCountForSurvivor);
                }
                log.record("cleanup: also propagated missing bpm/key/artwork into OneLibrary (id="
                           + plan.survivor.sourceId + ")");
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &e) {
                // OneLibrary does not list this file, so there is nothing
                // to mirror and nothing in disagreement: a stick's three
                // catalogs need not hold the same rows, and on real
                // sticks they do not. Treated as a failure this aborted a
                // whole Clean Up that had nothing to do with OneLibrary --
                // 41 tracks removed from two catalogs, the save stopped,
                // and the one thing actually missing was a row that was
                // never there.
                log.record("cleanup: OneLibrary does not list \"" + plan.survivor.title
                           + "\", so there was nothing to propagate: " + e.what());
            } catch (const std::exception &e) {
                log.record("cleanup: OneLibrary field propagation failed for \"" + plan.survivor.title
                           + "\": " + e.what());
                // Not a success: the survivor's bpm/key/artwork would reach
                // DeviceLibrary and not Device Library Plus, one library
                // disagreeing with itself. Failing the change makes the save
                // loop put back everything it wrote, in every catalog, so
                // the group is left exactly as it was rather than logged
                // under a save that said it all went through.
                return ChangeOutcome::failure(
                    QStringLiteral("Could not copy the missing bpm/key/artwork onto \"%1\" in Device Library "
                                   "Plus: %2. The save stops here and puts back what this change wrote, so "
                                   "DeviceLibrary and Device Library Plus stay in agreement.")
                        .arg(QString::fromStdString(plan.survivor.title), QString::fromUtf8(e.what())));
            }
        }
    }

    // Scheduling a doomed copy's FILE for deletion, which has to happen
    // whether or not that copy had a row in this page's catalog. It is a
    // lambda because two paths below need it and they used to have only
    // one between them.
    auto scheduleFileForDeletion = [&](const domain::Track &doomed) {
        // Two rows naming ONE file: removing one of them frees nothing,
        // because the copy being kept is that same file. Listing it
        // would put the kept track on the Free Up Space page and
        // leave it there for good -- resolvePendingDeletions() sees a
        // file the library still references, buckets it as still
        // referenced, and never clears an entry it will not act on.
        // Nothing is destroyed by that (the same check is what stops the
        // deletion), but the page would go on offering a track the DJ is
        // using.
        // A copy whose file is missing (#438): nothing to delete, and a line
        // for it would wait on Free Up Space for a file that never comes.
        if (std::find(plan.missingFiles.begin(), plan.missingFiles.end(), doomed.filePath) != plan.missingFiles.end()) {
            log.record("cleanup: the file of \"" + doomed.title + "\" is missing, so nothing is scheduled for "
                       "deletion");
            return;
        }
        if (application::normalizedPathKey(doomed.filePath) == application::normalizedPathKey(plan.survivor.filePath)) {
            log.record("cleanup: \"" + doomed.title + "\" is another row for the file being kept, so nothing is "
                       "scheduled for deletion");
            return;
        }
        // On-stick state, appended per doomed copy: whatever this save
        // gets through has its manifest line, cancelled or not.
        infrastructure::cleanup::PendingDeletion pending;
        pending.format = format.toStdString();
        pending.filePath = doomed.filePath;
        pending.title = doomed.title;
        pending.artist = doomed.artist;
        pending.backupId = w.dbBackupId;
        w.manifest.append(pending);
    };

    for (const auto &doomed : plan.toRemove) {
        if (doomed.isUnreferenced) {
            // No catalog row to remove and no sourceId a writer would
            // recognise -- its sourceId is a file path. Handled after this
            // loop, by recordStrayFilesForDeletion().
            continue;
        }
        // Every row this copy has in the page's catalog: one file can be
        // listed twice in the same database (exportLibrary.db does it).
        const std::vector<std::string> doomedIds = domain::rowIdsIn(doomed, primaryFormat);
        if (doomedIds.empty()) {
            // This copy has no row in the page's catalog (it was read from
            // another one); its own catalog's removal happens in the
            // per-catalog loop below.
            //
            // Its FILE still has to be scheduled here. This used to
            // `continue` straight past the append at the end of the
            // loop, so a copy catalogued only in another format had its
            // row removed by that loop and its file left on the stick,
            // referenced by nothing and listed for deletion by nothing
            // -- the exact clutter this change was asked to clear.
            scheduleFileForDeletion(doomed);
            continue;
        }
        for (const std::string &doomedId : doomedIds) {
            fc.cleanupWriter->removeTrackReplacingWith(doomedId, survivorId);
            w.session.noteItemApplied();
            log.record("cleanup: removed duplicate track id=" + doomedId + " (\"" + doomed.title
                       + "\"), replaced by survivor id=" + survivorId);
        }

        // The doomed copy's Device Library Plus row, under the same rule
        // as the cue mirror above. Without this the row is left pointing
        // at a file this change is about to schedule for deletion,
        // becoming an orphan (this is exactly how real orphaned rows
        // were found on production data, see docs/onelibrary-format.md)
        // -- and a player reading Device Library Plus still offers a
        // copy the page said had been removed, which is the same shape
        // as RepairIssueChange's broken-row removal (2137fcd4).
        if (!fc.pioneerRoot.empty() && !doomed.filePath.empty() && !plan.survivor.filePath.empty()
            && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(fc.pioneerRoot) && !oneLibraryWrittenAsCatalog) {
            try {
                // Reassigns the doomed row's OneLibrary playlist
                // memberships onto the survivor instead of dropping
                // them -- see removeTrackByPathReplacingWith()'s comment.
                sharedOneLibraryWriter(ctx, fc.pioneerRoot)
                    .removeTrackByPathReplacingWith(doomed.filePath, plan.survivor.filePath);
                log.record("cleanup: also removed OneLibrary row for id=" + doomed.sourceId);
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &e) {
                // The copy being removed is not listed there at all: no
                // second row to remove and nothing in disagreement. The
                // same non-event hasTrackAtPath() stands for in
                // mirrorCuesToSharingRowsOrExplain(), and the same one the field
                // propagation above tolerates -- 635 of 1118 tracks on a
                // real stick are in that position.
                //
                // This used to cover the survivor's row going missing
                // too, because both lookups threw one type: Device
                // Library Plus listing the doomed copy and not the copy
                // being kept left the doomed row in place, pointing at a
                // file this same save schedules for deletion, and said
                // nothing. OneLibrarySurvivorMissing is its own type for
                // that reason and lands in the failure below.
                log.record("cleanup: OneLibrary does not list \"" + doomed.title + "\", nothing to remove: "
                           + e.what());
            } catch (const infrastructure::onelibrary::OneLibrarySameRow &e) {
                // Two catalog rows for one audio file: a duplicate group
                // like any other in DeviceLibrary, but OneLibrary keys on
                // the path, so both sides are one content row there. The
                // row the group keeps is already the row it has, and
                // there is nothing to remove. Failing the save over it
                // would leave that pair impossible to clean up at all.
                log.record("cleanup: OneLibrary lists \"" + doomed.title
                           + "\" under the same row as the copy being kept, nothing to remove: " + e.what());
            } catch (const infrastructure::onelibrary::OneLibrarySurvivorMissing &e) {
                log.record("cleanup: OneLibrary lists \"" + doomed.title
                           + "\" but not the copy being kept, so its row cannot be repointed: " + e.what());
                // What this refusal does NOT claim: that something would
                // be lost from that catalog. The copy being kept was
                // never in it. What it does say is that this row cannot
                // be dealt with correctly here, because its playlist
                // entries have nowhere to go, and the file it names is
                // about to be scheduled for deletion. Dropping the row
                // and its Device Library Plus playlist entries instead
                // is a judgement call for a person, not for this catch.
                return ChangeOutcome::failure(
                    QStringLiteral("Could not remove \"%1\" from Device Library Plus: the copy being kept is not "
                                   "listed there, so this duplicate's entry cannot be moved onto it. Nothing was "
                                   "written.")
                        .arg(QString::fromStdString(doomed.title)));
            } catch (const std::exception &e) {
                log.record("cleanup: OneLibrary row removal failed for \"" + doomed.title + "\": " + e.what());
                // The row is listed and could not be removed, so the copy
                // is gone from DeviceLibrary and still offered by Device
                // Library Plus, pointing at a file this save schedules
                // for deletion. Failing makes the save loop put back
                // everything this change wrote, in every catalog.
                return ChangeOutcome::failure(
                    QStringLiteral("Could not remove \"%1\" from Device Library Plus: %2. The save stops here and "
                                   "puts back what this change wrote, so DeviceLibrary and Device Library Plus "
                                   "stay in agreement.")
                        .arg(QString::fromStdString(doomed.title), QString::fromUtf8(e.what())));
            }
        }

        scheduleFileForDeletion(doomed);
    }

    // Every OTHER catalog listing this file. Cue merge FIRST, then
    // removal, per catalog: removing a row drops the cues stored on it,
    // so a catalog whose survivor row was never given the merged set
    // loses whatever only the doomed row held. That is the whole reason
    // this cannot be one write repeated -- each catalog has its own
    // survivor row, its own doomed rows, and its own cues to preserve.
    //
    // ctx.shared() is already keyed, so a per-format context sits beside
    // the primary one in the same save: one FormatWriteSession per
    // catalog, each with its own backup, exactly as SyncPlanChange does
    // it. Reached for a collapsed plan, which is every plan the Clean Up
    // page makes: collapseForCleanupScan() runs on every scan. (This
    // comment used to say the loop did not run yet. It does, and every
    // collapsed-plan question in this file is live.)
    for (const auto &[secondaryFormat, secondaryPath] : catalogsToWrite) {
        if (secondaryFormat == m_format.toStdString()) {
            continue;
        }
        const auto targets = domain::writeTargetsFor(plan, secondaryFormat);
        CleanupWriterContext &sw = secondaryContext(secondaryFormat, secondaryPath, targets);

        // Same fallback the primary path uses, and for the same reason:
        // whatever filesToBackup() already declared is deduplicated by
        // backupOnce(), and anything it could not is covered here before
        // this catalog is touched.
        for (const auto &f :
             filesWrittenFor(scopeFor(plan, secondaryFormat), {secondaryFormat, targets.survivorSourceId}, secondaryPath, ctx)) {
            ctx.backupOnce(f, "duplicate-file-cleanup");
        }

        if (domain::catalogNeedsMergedCues(plan, secondaryFormat)) {
            const std::vector<domain::CuePoint> merged = domain::mergedCuesFor(plan, secondaryFormat);
            sw.context.cueWriter->writeHotCues(targets.survivorSourceId, merged);
            sw.session.noteItemApplied();
            if (secondaryFormat != "engine") {
                recordCuesLeftOut(ctx, plan.survivor.filePath, targets.survivorSourceId, merged);
            }
            log.record("cleanup: wrote merged cues onto the " + secondaryFormat + " survivor row id="
                       + targets.survivorSourceId);
        }

        // Play history onto this catalog's survivor row as well, in the form
        // this catalog keeps: the count in rekordbox and OneLibrary, the
        // last-played time in Engine. Written per catalog, not only on the
        // page's own: a count merged on the Engine page (which has nowhere
        // to keep one) was otherwise lost, and OneLibrary kept its old count
        // beside rekordbox's new one.
        //
        // Best-effort, logged and carried on past: the page's own catalog
        // may already have had rows removed by now, and a play count is not
        // worth failing the rest of the cleanup over.
        if (!targets.survivorSourceId.empty()) {
          try {
            if (secondaryFormat == "rekordbox" && plan.playCountForSurvivor) {
                infrastructure::rekordbox::PdbRowWriter playWriter(sw.effectiveRoot + "/rekordbox/export.pdb");
                if (!playWriter.setTrackPlayCount(static_cast<uint32_t>(std::stoul(targets.survivorSourceId)),
                                                  *plan.playCountForSurvivor)) {
                    throw std::runtime_error("no rekordbox row id=" + targets.survivorSourceId
                                             + " took the play count");
                }
                if (!playWriter.commit()) {
                    throw std::runtime_error(playWriter.notWrittenText());
                }
                sw.session.noteItemApplied();
                log.record("cleanup: merged the play count onto the rekordbox survivor row id="
                           + targets.survivorSourceId);
            } else if (secondaryFormat == "engine" && plan.lastPlayedAtForSurvivor) {
                // cueWriter is always this concrete type for Engine, as on the primary path.
                static_cast<infrastructure::engine::LibdjinteropEngineCueWriter *>(sw.context.cueWriter.get())
                    ->setLastPlayedAt(targets.survivorSourceId, *plan.lastPlayedAtForSurvivor);
                sw.session.noteItemApplied();
                log.record("cleanup: set the latest last-played time on the Engine survivor row id="
                           + targets.survivorSourceId);
            }
          } catch (const std::exception &e) {
            log.record("cleanup: play history not merged into " + secondaryFormat + " for \"" + plan.survivor.title
                       + "\": " + e.what());
          }
        }

        // OneLibrary's kept row, by its id: the plan's play count where it
        // holds fewer, and where it has none the tempo, key and cover
        // export.pdb's kept row ends up with (#464).
        if (secondaryFormat == "onelibrary" && !targets.survivorSourceId.empty()) {
            const auto gifts = domain::oneLibraryGiftsFor(plan, m_format == QLatin1String("rekordbox"))
                                   .value_or(domain::OneLibraryGifts{});
            try {
                if (gifts.bpm > 0.0 || !gifts.key.empty() || !gifts.artworkPath.empty() || plan.playCountForSurvivor) {
                    const auto filled = sharedOneLibraryWriter(ctx, sw.effectiveRoot, sw.realStickRootForOneLib)
                                            .fillGapsForContent(std::stoll(targets.survivorSourceId), gifts.bpm,
                                                                gifts.key, gifts.artworkPath,
                                                                plan.playCountForSurvivor);
                    for (const std::string &what : filled.leftOut) {
                        log.record("cleanup: left out of the OneLibrary survivor row id=" + targets.survivorSourceId
                                   + ": " + what);
                    }
                    if (!filled.written.empty()) {
                        std::string columns;
                        for (const std::string &column : filled.written) {
                            const std::string field = column == "bpmx100"       ? "its tempo"
                                                      : column == "key_id"      ? "its key"
                                                      : column == "image_id"    ? "its cover"
                                                      : column == "djPlayCount" ? "a higher play count"
                                                                                : column;
                            columns += (columns.empty() ? "" : ", ") + field;
                        }
                        sw.session.noteItemApplied();
                        log.record("cleanup: gave the OneLibrary survivor row id=" + targets.survivorSourceId + " "
                                   + columns);
                    }
                }
            } catch (const std::exception &e) {
                log.record("cleanup: OneLibrary fields not written for \"" + plan.survivor.title + "\": " + e.what());
                return ChangeOutcome::failure(
                    QStringLiteral("Could not give \"%1\" in Device Library Plus what its removed copies had: %2. "
                                   "The save stops here and puts back what this change wrote.")
                        .arg(QString::fromStdString(plan.survivor.title), QString::fromUtf8(e.what())));
            }
        }

        for (const auto &doomedId : targets.doomedSourceIds) {
            sw.context.cleanupWriter->removeTrackReplacingWith(doomedId, targets.survivorSourceId);
            sw.session.noteItemApplied();
            log.record("cleanup: removed the " + secondaryFormat + " row id=" + doomedId
                       + ", replaced by survivor id=" + targets.survivorSourceId);
        }
    }

    // One manifest line per doomed FILE, not per catalog row: the file is
    // deleted once however many catalogs listed it, and the primary pass
    // above has already written those lines.
    recordStrayFilesForDeletion(w.manifest, plan, format.toStdString(), log);
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> CleanupGroupChange::rowsByNumber() const
{
    std::vector<NumberedRow> rows = numberedRowsOf(m_plan.survivor, m_format, m_path);
    for (const domain::Track &copy : m_plan.toRemove) {
        const auto more = numberedRowsOf(copy, m_format, m_path);
        rows.insert(rows.end(), more.begin(), more.end());
    }
    return rows;
}

}  // namespace seabass::gui
