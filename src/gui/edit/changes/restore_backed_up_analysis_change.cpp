// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/restore_backed_up_analysis_change.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/restored_grid_over_cues.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/edited_file.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/local/metadata_analysis_restore.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using infrastructure::local::AnalysisLibraryEngine;
using infrastructure::local::AnalysisLibraryOneLibrary;
using infrastructure::local::AnalysisLibraryRekordbox;

namespace
{

constexpr const char *Label = "metadata-restore";

std::string exportPdbUnder(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

bool isFile(const std::string &path)
{
    std::error_code ec;
    // Prefixed, since Windows calls a file past MAX_PATH not there.
    return fs::is_regular_file(infrastructure::longPathSafe(pathFromUtf8(path)), ec);
}

bool isAnlzLibrary(const std::string &library)
{
    return library == AnalysisLibraryRekordbox || library == AnalysisLibraryOneLibrary;
}

// The analyses the save did not put back, by change id: the track and why.
struct NotPutBack
{
    std::map<QString, std::pair<QString, QString>> tracks;
};

// Said once the save has committed, in one sentence however many.
void noteNotPutBack(SaveContext &ctx, const QString &id, const QString &track, const std::string &why)
{
    static const std::string key = "metadata-restore:analysis-not-put-back";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<NotPutBack>(key, [&]() {
        created = true;
        return std::make_unique<NotPutBack>();
    });
    notes.tracks[id] = {track, QString::fromStdString(why)};
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
        const auto *notes = ctx.sharedForWholeSaveIfPresent<NotPutBack>(key);
        if (!notes) {
            return;
        }
        int count = 0;
        std::pair<QString, QString> first;
        for (const auto &[id, track] : notes->tracks) {
            if (after.appliedIds.contains(id) && count++ == 0) {
                first = track;
            }
        }
        if (count == 1) {
            ctx.addSummaryNote(QStringLiteral("The backed-up beat grid and waveforms of \"%1\" were not put back: %2.")
                                   .arg(first.first, first.second));
        } else if (count > 1) {
            ctx.addSummaryNote(QStringLiteral("The backed-up beat grids and waveforms of %1 tracks were not put back. "
                                              "\"%2\": %3. The save log names the others.")
                                   .arg(count)
                                   .arg(first.first, first.second));
        }
    });
}

// The analyses left whole over cue points (#453), by change id: the track
// and why.
struct LeftOverCues
{
    std::map<QString, std::pair<QString, QString>> tracks;
};

// Said once the save has committed, naming the track and why.
void noteLeftOverCues(SaveContext &ctx, const QString &id, const QString &track, const std::string &why)
{
    static const std::string key = "metadata-restore:analysis-left-over-cues";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<LeftOverCues>(key, [&]() {
        created = true;
        return std::make_unique<LeftOverCues>();
    });
    notes.tracks[id] = {track, QString::fromStdString(why)};
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
        const auto *notes = ctx.sharedForWholeSaveIfPresent<LeftOverCues>(key);
        if (!notes) {
            return;
        }
        int count = 0;
        std::pair<QString, QString> first;
        for (const auto &[id, track] : notes->tracks) {
            if (after.appliedIds.contains(id) && count++ == 0) {
                first = track;
            }
        }
        if (count == 1) {
            ctx.addSummaryNote(QStringLiteral("Analysis left as it is for \"%1\": %2.").arg(first.first, first.second));
        } else if (count > 1) {
            ctx.addSummaryNote(QStringLiteral("Analysis left as it is for %1 tracks: their backed-up beat grids would "
                                              "move the beat under cue points set on today's grids, or could not be "
                                              "compared with them. \"%2\": %3. The save log names the others.")
                                   .arg(count)
                                   .arg(first.first, first.second));
        }
    });
}

// The tracks whose lost .EXT went back without the cue points the backup's
// has, as the save writes none there either (#574), by change id.
struct WithoutTheirCues
{
    std::map<QString, QString> tracks;
};

// Said once the save has committed: right where the DJ left the cues
// unticked, and the only sign of it where something else kept them out.
// `stickRoot`: Sync Cue Points is named only where Engine is on the stick.
void noteWithoutTheirCues(SaveContext &ctx, const QString &id, const QString &track, const std::string &stickRoot)
{
    static const std::string key = "metadata-restore:analysis-without-its-cues";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<WithoutTheirCues>(key, [&]() {
        created = true;
        return std::make_unique<WithoutTheirCues>();
    });
    notes.tracks[id] = track;
    if (!created) {
        return;
    }
    std::error_code ec;
    const bool engine = fs::exists(infrastructure::engine::engineMainDatabasePath(pathFromUtf8(stickRoot)), ec);
    ctx.onAfterCommit([&ctx, engine](const SaveContext::AfterCommit &after) {
        const auto *notes = ctx.sharedForWholeSaveIfPresent<WithoutTheirCues>(key);
        if (!notes) {
            return;
        }
        int count = 0;
        QString first;
        for (const auto &[id, track] : notes->tracks) {
            if (after.appliedIds.contains(id) && count++ == 0) {
                first = track;
            }
        }
        if (count == 0) {
            return;
        }
        const QString what = count == 1
            ? QStringLiteral("The lost analysis file of \"%1\" was put back without the backup's cue points: they were "
                             "not part of this save.").arg(first)
            : QStringLiteral("The lost analysis files of %1 tracks were put back without the backup's cue points: they "
                             "were not part of this save. \"%2\" is one, the save log names the others.")
                  .arg(count).arg(first);
        // The page reads the stick again after a save and mostly offers them
        // then. Undo Last Save takes back every track, so it comes last.
        const QString again = count == 1
            ? QStringLiteral(" The backup still has them. If the track is still listed in Restore Metadata, tick its cue "
                             "points there and save again.")
            : QStringLiteral(" The backup still has them. If the tracks are still listed in Restore Metadata, tick their "
                             "cue points there and save again.");
        const QString sync = engine ? QStringLiteral(" If not, Sync Cue Points can copy the ones Engine has.") : QString();
        ctx.addSummaryNote(what + again + sync
                           + QStringLiteral(" Otherwise use Undo Last Save, which takes back the whole save, open Restore "
                                            "Metadata again and tick the cue points with the beat grid."));
    });
}

// The stick's analysis files as they will be with `files` written.
class PlannedAnlzFiles : public infrastructure::rekordbox::FilesystemAnlzSource
{
public:
    PlannedAnlzFiles(const std::string &pioneer, const std::vector<infrastructure::local::AnlzFileToWrite> &files)
        : FilesystemAnlzSource(pioneer), m_pioneer(pathFromUtf8(pioneer)), m_files(files)
    {
    }
    std::optional<std::string> read(const std::string &relativePath, bool *damaged = nullptr) override
    {
        for (const auto &file : m_files) {
            if (file.path == m_pioneer / pathFromUtf8(relativePath)) {
                return file.bytes;
            }
        }
        return FilesystemAnlzSource::read(relativePath, damaged);
    }

private:
    std::filesystem::path m_pioneer;
    const std::vector<infrastructure::local::AnlzFileToWrite> &m_files;
};

}  // namespace

RestoreBackedUpAnalysisChange::RestoreBackedUpAnalysisChange(std::string audioFile, std::string stickPath,
                                                             QString stickRoot, QString pioneerRoot, QString enginePath,
                                                             std::vector<Analysis> analyses,
                                                             std::vector<std::int64_t> engineRows, QString title,
                                                             int itemCountHint, bool cuesAlsoRestored)
    : m_audioFile(std::move(audioFile)), m_stickPath(std::move(stickPath)), m_stickRoot(std::move(stickRoot)),
      m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_analyses(std::move(analyses)),
      m_engineRows(std::move(engineRows)), m_title(std::move(title)), m_itemCountHint(itemCountHint),
      m_cuesAlsoRestored(cuesAlsoRestored)
{
    if (m_audioFile.empty() || m_stickRoot.isEmpty() || m_stickPath.empty() || m_stickPath.front() != '/') {
        throw std::invalid_argument("RestoreBackedUpAnalysisChange: a file on a stick is required");
    }
    if (m_analyses.empty()) {
        throw std::invalid_argument("RestoreBackedUpAnalysisChange: nothing to put back");
    }
    for (const Analysis &a : m_analyses) {
        if (isAnlzLibrary(a.analysis.library)) {
            if (m_pioneerRoot.isEmpty() || a.analyzePath.rfind("/PIONEER/", 0) != 0 || (!a.load && a.analysis.anlzFiles.empty())) {
                throw std::invalid_argument("RestoreBackedUpAnalysisChange: \"" + a.analyzePath
                                            + "\" is no analysis file on this stick");
            }
        } else if (a.analysis.library == AnalysisLibraryEngine) {
            if (m_enginePath.isEmpty() || (!a.load && !a.analysis.engineColumns)) {
                throw std::invalid_argument("RestoreBackedUpAnalysisChange: an Engine analysis with no Engine library");
            }
        } else {
            throw std::invalid_argument("RestoreBackedUpAnalysisChange: an analysis of no library");
        }
    }
}

QString RestoreBackedUpAnalysisChange::idFor(const std::string &stickPath)
{
    // The owner is the metadata restore's (RestoreMetadataChange): one
    // track's restore is one unit, its cues and its analysis.
    return QStringLiteral("metadata-restore:analysis:")
           + QString::fromStdString(editedFileKey(stickPath));
}

QString RestoreBackedUpAnalysisChange::id() const
{
    return idFor(m_stickPath);
}

QStringList RestoreBackedUpAnalysisChange::unitKeys() const
{
    return {QStringLiteral("metadata-restore:") + QString::fromStdString(application::normalizedPathKey(m_audioFile))};
}

QString RestoreBackedUpAnalysisChange::description() const
{
    return QStringLiteral("Restore the backed-up beat grid and waveforms of \"%1\"").arg(subject());
}

QString RestoreBackedUpAnalysisChange::subject() const
{
    return m_title.isEmpty() ? pathToQString(pathFromUtf8(m_audioFile).filename()) : m_title;
}

QString RestoreBackedUpAnalysisChange::unit() const
{
    return QStringLiteral("tracks");
}

QString RestoreBackedUpAnalysisChange::verb() const
{
    return QStringLiteral("given back their backed-up beat grids and waveforms");
}

QStringList RestoreBackedUpAnalysisChange::formatsTouched() const
{
    QStringList formats;
    for (const Analysis &a : m_analyses) {
        if (isAnlzLibrary(a.analysis.library)) {
            formats << QStringLiteral("rekordbox") << QStringLiteral("onelibrary");
        } else {
            formats << QStringLiteral("engine");
        }
    }
    formats.removeDuplicates();
    return formats;
}

QStringList RestoreBackedUpAnalysisChange::targetPaths() const
{
    QStringList paths;
    if (!m_pioneerRoot.isEmpty()) {
        paths << m_pioneerRoot;
    }
    if (!m_enginePath.isEmpty()) {
        paths << m_enginePath;
    }
    return paths;
}

std::string RestoreBackedUpAnalysisChange::ledgerStickRoot() const
{
    return infrastructure::paths::normalStickRootForCatalogPath(
        (m_pioneerRoot.isEmpty() ? m_enginePath : m_pioneerRoot).toStdString());
}

std::string RestoreBackedUpAnalysisChange::ledgerKey() const
{
    return analysisLedgerKeyOf(m_audioFile, ledgerStickRoot());
}

std::vector<BackupTarget> RestoreBackedUpAnalysisChange::filesToBackup(SaveContext &) const
{
    std::vector<BackupTarget> targets;
    const std::string stickRoot = ledgerStickRoot();
    const std::string pioneer = m_pioneerRoot.toStdString();
    bool anlz = false;
    bool engine = false;
    for (const Analysis &a : m_analyses) {
        if (isAnlzLibrary(a.analysis.library)) {
            anlz = true;
            for (const char *extension : {"DAT", "EXT", "2EX"}) {
                targets.push_back(
                    {pathToUtf8(infrastructure::local::anlzSetFile(pathFromUtf8(pioneer), a.analyzePath, extension)),
                     Label, true});
            }
        } else {
            engine = true;
        }
    }
    if (anlz) {
        if (isFile(exportPdbUnder(pioneer))) {
            targets.push_back({exportPdbUnder(pioneer), Label});
        }
        if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
            targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
        }
    }
    if (engine) {
        // The overview files go through the writer's sink, which backs
        // each up as it writes it (engineAnalysisWriterFor()).
        targets.push_back({FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()), Label});
        targets.push_back({beatGridLedgerFileOf(stickRoot), Label, true});
    }
    if (auto ledger = analysisLedgerBackupTarget(stickRoot, Label)) {
        targets.push_back(*ledger);
    }
    if (anlz && m_cueOrigins) {
        domain::Track row;
        row.filePath = m_audioFile;
        if (auto origins = cueOriginsBackupTarget(pioneer, row, Label)) {
            targets.push_back(*origins);
        }
    }
    return targets;
}

ChangeOutcome RestoreBackedUpAnalysisChange::apply(SaveContext &ctx)
{
    using namespace infrastructure;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string stickRoot = ledgerStickRoot();
    const std::string key = ledgerKey();
    const std::string name = "\"" + subject().toStdString() + "\" (" + m_stickPath + ")";
    std::vector<std::string> done;
    const auto refuse = [&](const std::string &why) {
        ctx.log().record(std::string(Label) + ": " + name
                         + ": the backed-up beat grid and waveforms not restored, nothing written: " + why);
        noteNotPutBack(ctx, id(), subject(), why);
        return ChangeOutcome::skip();
    };
    // A library whose only row for the file may be another's (#479); beside
    // the file's own such a row stays as it is, which the summary says.
    std::set<std::string> besideNotTold;
    const auto notTold = [&](const char *library) {
        return refuse(rowNotToldReason({library}, QStringLiteral("restore the track again")));
    };
    // A grid that would move the beat from under a cue point set on
    // today's grid (#453): the whole analysis stays, and the save says why.
    // Answered "anyway": as far as the row said.
    const auto leaves = [&](const application::RestoredGridFinding &finding) {
        return finding.over != application::GridOverCues::GoesIn
               && !(m_gridOverCuesAnswered && application::anywayCovers(finding, m_gridOverCuesUpTo));
    };
    const auto leaveOverCues = [&](const application::RestoredGridFinding &finding) {
        const std::string why =
            m_gridOverCuesAnswered
                ? application::gridOverCuesReason(finding, "the backup's beat grid", m_gridOverCuesUpTo)
                : application::gridOverCuesReason(finding, "the backup's beat grid");
        ctx.log().record(std::string(Label) + ": " + name + ": Analysis left as it is, nothing written: " + why);
        noteLeftOverCues(ctx, id(), subject(), why);
        return ChangeOutcome::skip();
    };
    auto &catalogs = LibraryCatalogCache::instance();
    std::vector<Analysis> analyses = m_analyses;
    for (Analysis &a : analyses) {
        if (!a.load) {
            continue;
        }
        std::string error;
        const std::string library = a.analysis.library;
        auto loaded = a.load(&error);
        if (!loaded || loaded->library != library) {
            return refuse("the " + library + " analysis cannot be read from the backup"
                          + (error.empty() ? std::string() : ": " + error));
        }
        a.analysis = std::move(*loaded);
    }

    try {
        // The audio: the analysis is of one encoding of it (Q8).
        std::error_code ec;
        const std::uintmax_t audioBytes = fs::file_size(pathFromUtf8(m_audioFile), ec);
        if (ec) {
            return refuse("its audio file is not on the stick");
        }
        for (const Analysis &a : analyses) {
            if (!local::RestoreOntoAnotherAudioSize
                && (a.analysis.audioBytes == 0 || a.analysis.audioBytes != audioBytes)) {
                return refuse(a.analysis.audioBytes == 0
                                  ? "the size of the audio file the " + a.analysis.library
                                        + " analysis was kept for is not known"
                                  : "its audio file is another size than when the " + a.analysis.library
                                        + " analysis was kept, so it is of another encoding");
            }
        }

        // rekordbox's libraries: each set planned, the rows that name it
        // checked, before anything is written.
        std::map<std::string, const Analysis *> bySet;
        for (const Analysis &a : analyses) {
            if (!isAnlzLibrary(a.analysis.library)) {
                continue;
            }
            const std::string setKey = application::normalizedPathKey(a.analyzePath);
            const auto [at, fresh] = bySet.emplace(setKey, &a);
            if (!fresh && at->second->analysis.anlzFiles != a.analysis.anlzFiles) {
                return refuse("rekordbox's two libraries name one set of analysis files (" + a.analyzePath
                              + ") and their backups differ");
            }
        }
        std::vector<local::AnlzFileToWrite> files;
        std::vector<std::string> keptAsTheyAre;
        bool withoutItsCues = false;
        std::map<std::string, std::optional<std::string>> datNow;   // set key -> the .DAT as it is
        std::map<std::string, std::string> datPutBack;              // set key -> the .DAT put back
        for (const auto &[setKey, a] : bySet) {
            const local::AnlzPutBackPlan plan = local::planAnlzPutBack(
                pathFromUtf8(pioneer), a->analyzePath, a->analysis,
                m_cuesAlsoRestored || local::RestoreKeptCueListsWithoutCues);
            if (!plan.refusal.empty()) {
                return refuse(plan.refusal);
            }
            withoutItsCues = withoutItsCues || plan.extWithoutItsCues;
            for (const std::string &extension : plan.keptAsTheyAre) {
                keptAsTheyAre.push_back(a->analyzePath.substr(0, a->analyzePath.size() - 3) + extension);
            }
            for (const auto &file : plan.files) {
                if (file.path.extension() == ".DAT") {
                    datNow[setKey] = file.current;
                    datPutBack[setKey] = file.bytes;
                }
                files.push_back(file);
            }
        }

        // Each set's grid under the cue points set on its grid now, before
        // anything is written (#453).
        {
            for (const auto &[setKey, a] : bySet) {
                const auto putBack = datPutBack.find(setKey);
                if (putBack == datPutBack.end()) {
                    continue;  // the .DAT stays as it is
                }
                const auto now = datNow.find(setKey);
                const auto finding =
                    local::anlzSetGridOverCues(pathFromUtf8(pioneer), a->analyzePath, now == datNow.end() ? std::nullopt : now->second,
                                    putBack->second, m_cuesAfter.rekordbox, m_cuesAfter.gridsOwn);
                if (leaves(finding)) {
                    return leaveOverCues(finding);
                }
            }
        }

        // The rows: export.pdb's and exportLibrary.db's for the file, and
        // the tempo each gets back (C). A library nothing goes back into is
        // not named here, and can still tell two tracks apart.
        {
            const auto below = [&](const QString &named, const char *folder) {
                return named.isEmpty() ? pathToUtf8(pathFromUtf8(stickRoot) / folder) : named.toStdString();
            };
            learnTwoTracks(ctx, below(m_pioneerRoot, "PIONEER"), below(m_enginePath, "Engine Library"), m_audioFile);
        }
        FormatWriteSession *rekordboxSession = nullptr;
        std::optional<rekordbox::PdbRowWriter> pdbRows;
        std::vector<std::uint32_t> pdbTempoRows;
        std::uint32_t pdbTempo = 0;
        std::vector<std::int64_t> oneTempoRows;
        std::int64_t oneTempo = 0;
        const auto followsGrid = [&](const std::string &setKey, std::optional<std::int64_t> rowTempo) {
            if (!local::RestoreRowTempoOnlyWhereItFollowsTheGrid) {
                return true;
            }
            const auto now = datNow.find(setKey);
            if (now == datNow.end() || !now->second || now->second->empty()) {
                return false;
            }
            const auto gridTempo = local::anlzGridTempo(*now->second);
            return gridTempo && rowTempo && *gridTempo == *rowTempo;
        };
        int tempoLeft = 0;
        for (const Analysis &a : analyses) {
            const std::string setKey = application::normalizedPathKey(a.analyzePath);
            if (a.analysis.library == AnalysisLibraryRekordbox) {
                if (!isFile(exportPdbUnder(pioneer))) {
                    return refuse("the stick has no export.pdb for the rekordbox analysis");
                }
                rekordboxSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, m_itemCountHint, Label);
                pdbRows.emplace(exportPdbUnder(rekordboxSession->writeRoot()));
                const auto *index = sharedAnlzPathIndex(ctx, m_pioneerRoot);
                bool named = false;
                std::vector<std::uint32_t> ids;
                auto &ask = askWhoseRow(ctx);
                ids = pdbRows->trackIdsForFile(pioneer, m_audioFile, &ask);
                if (ask.unsure) {
                    if (ids.empty()) {
                        return notTold("rekordbox");
                    }
                    besideNotTold.insert("rekordbox");
                }
                for (const std::uint32_t row : ids) {
                    const auto path = index ? index->pathFor(row) : rekordbox::findAnlzPathForTrackId(pioneer, row);
                    if (!path || application::normalizedPathKey(*path) != setKey) {
                        continue;
                    }
                    named = true;
                    const auto now = pdbRows->trackTempoAndKeyId(row);
                    if (!a.analysis.rowTempo || !now) {
                        continue;
                    }
                    if (!followsGrid(setKey, static_cast<std::int64_t>(now->tempo))) {
                        tempoLeft++;
                        continue;
                    }
                    if (*a.analysis.rowTempo < 0 || *a.analysis.rowTempo > 0xffffffffLL) {
                        return refuse("the tempo kept is not one a row holds");
                    }
                    pdbTempo = static_cast<std::uint32_t>(*a.analysis.rowTempo);
                    pdbTempoRows.push_back(row);
                }
                if (!named) {
                    return refuse("no export.pdb row of the file names " + a.analyzePath + " now");
                }
            } else if (a.analysis.library == AnalysisLibraryOneLibrary) {
                if (!onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
                    return refuse("the stick has no exportLibrary.db for the OneLibrary analysis");
                }
                auto &writer = sharedOneLibraryWriter(ctx, pioneer);
                try {
                    auto &ask = askWhoseRow(ctx);
                    const bool none = writer.contentIdsForFile(m_audioFile, ask).empty();
                    if (ask.unsure && none) {
                        return notTold("onelibrary");
                    }
                    if (ask.unsure) {
                        besideNotTold.insert("onelibrary");
                    }
                } catch (const onelibrary::OneLibraryRowMissing &) {
                    // Two spellings of the file itself: as below.
                }
                // By what the rows name, whether or not the files are there:
                // a set that is gone is what a restore puts back.
                const auto naming = writer.contentIdsNamingAnalysisSet(a.analyzePath);
                const auto rows = writer.tempoAndKeyIdsForPath(m_audioFile);
                const bool named = std::any_of(rows.begin(), rows.end(), [&](const auto &row) {
                    return std::find(naming.begin(), naming.end(), row.contentId) != naming.end();
                });
                if (!named) {
                    return refuse("no exportLibrary.db row of the file names " + a.analyzePath + " now");
                }
                for (const auto &row : rows) {
                    if (!a.analysis.rowTempo || !row.bpmx100) {
                        continue;
                    }
                    if (!followsGrid(setKey, row.bpmx100)) {
                        tempoLeft++;
                        continue;
                    }
                    oneTempo = *a.analysis.rowTempo;
                    oneTempoRows.push_back(row.contentId);
                }
            }
        }
        using PdbPutBack = rekordbox::PdbRowWriter::TrackTempoAndKeyPutBack;
        using OnePutBack = onelibrary::OneLibraryCueWriter::TempoAndKeyPutBack;
        const PdbPutBack pdbValues{pdbTempo, PdbPutBack::Key::Leave, {}};
        OnePutBack oneValues;
        oneValues.bpmx100 = oneTempo;
        oneValues.key = OnePutBack::Key::Leave;
        try {
            // In memory until the commit after the analysis files.
            for (const std::uint32_t row : pdbTempoRows) {
                pdbRows->putBackTrackTempoAndKey(row, pdbValues);
            }
            if (!oneTempoRows.empty()) {
                sharedOneLibraryWriter(ctx, pioneer).checkTempoAndKeyPutBack(oneValues);
            }
        } catch (const std::exception &e) {
            return refuse(std::string("the tempo kept cannot be put back (") + e.what() + ")");
        }

        // Engine: the rows staged must be the file's rows now, and the
        // writer's preview must take each.
        const Analysis *engineAnalysis = nullptr;
        for (const Analysis &a : analyses) {
            if (a.analysis.library == AnalysisLibraryEngine) {
                engineAnalysis = &a;
            }
        }
        FormatWriteSession *engineSession = nullptr;
        if (engineAnalysis) {
            engineSession = &sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, Label);
            engine::EngineTrackFileIndex::Spellings spellings;
            auto &ask = askWhoseRow(ctx);
            std::vector<std::int64_t> now = sharedEngineTrackFiles(ctx, *engineSession).idsForFile(m_audioFile, spellings, &ask);
            if (ask.unsure && now.empty()) {
                return notTold("engine");
            }
            if (ask.unsure) {
                besideNotTold.insert("engine");
            }
            std::vector<std::int64_t> staged = m_engineRows;
            std::sort(now.begin(), now.end());
            std::sort(staged.begin(), staged.end());
            if (now != staged || staged.empty()) {
                return refuse("its Engine rows are not the ones the restore was staged for");
            }
            auto &writer = engineAnalysisWriterFor(ctx, *engineSession, stickRoot);
            using Outcome = engine::LibdjinteropEngineCueWriter::BackedUpAnalysisPutBack::Outcome;
            for (const std::int64_t row : staged) {
                const auto preview =
                    writer.putBackAnalysis(std::to_string(row), *engineAnalysis->analysis.engineColumns, true);
                if (preview.outcome == Outcome::Refused || preview.outcome == Outcome::UnsupportedSchema) {
                    return refuse("Engine's row " + std::to_string(row) + ": "
                                  + (preview.reason.empty() ? std::string("an Engine library this writer does not know")
                                                            : preview.reason));
                }
                // The grid under the row's cue points (#453).
                if (preview.outcome != Outcome::AlreadyThere) {
                    const auto after = m_cuesAfter.engine.find(row);
                    const auto finding = writer.keptGridOverCues(
                        std::to_string(row), *engineAnalysis->analysis.engineColumns,
                        after != m_cuesAfter.engine.end() ? application::CuesToMeasure::these(after->second)
                                                          : application::CuesToMeasure::rowsNow(),
                        m_cuesAfter.gridsOwn);
                    if (leaves(finding)) {
                        return leaveOverCues(finding);
                    }
                }
            }
        }

        // The writes: every analysis file or none, then the rows.
        if (!files.empty()) {
            // The cues of each set that gets a file it had not, as the stick
            // has them until now.
            std::map<std::string, std::vector<domain::CuePoint>> cuesBefore;
            // Of a set whose .EXT is gone, where the scan sees none: what its
            // .DAT holds.
            std::map<std::string, std::vector<domain::CuePoint>> datCues;
            for (const auto &[setKey, a] : bySet) {
                const bool putBack = std::any_of(files.begin(), files.end(), [&, set = a](const auto &file) {
                    const std::string extension = pathToUtf8(file.path.extension());
                    return (!file.current || file.current->empty()) && extension != ".2EX"
                           && file.path == local::anlzSetFile(pathFromUtf8(pioneer), set->analyzePath, extension.substr(1));
                });
                if (!putBack) {
                    continue;
                }
                try {
                    const auto source = rekordbox::anlzSourceForPioneerRoot(pioneer);
                    const auto now = rekordbox::readAnalysisFileCues(*source, a->analyzePath, nullptr);
                    cuesBefore[a->analyzePath] = now.value_or(std::vector<domain::CuePoint>{});
                    if (!now) {
                        datCues[a->analyzePath] = rekordbox::readDatCues(*source, a->analyzePath);
                    }
                } catch (const rekordbox::AnalysisFileUnreadable &) {
                    // The cue write reads the file itself, and leaves the
                    // track alone where it cannot.
                }
            }
            for (const auto &[setKey, a] : bySet) {
                const auto was = cuesBefore.find(a->analyzePath);
                if (!m_cueOrigins || was == cuesBefore.end()) {
                    continue;
                }
                try {
                    PlannedAnlzFiles planned(pioneer, files);
                    const bool device = std::any_of(analyses.begin(), analyses.end(), [&, key = setKey](const Analysis &one) {
                        return one.analysis.library == local::AnalysisLibraryRekordbox
                               && application::normalizedPathKey(one.analyzePath) == key;
                    });
                    domain::Track row;
                    row.format = device ? "rekordbox" : "onelibrary";
                    row.filePath = m_audioFile;
                    row.title = m_title.toStdString();
                    row.analysisFile = a->analyzePath;
                    recordCueMoves(ctx, pioneer, row, local::cueOriginsLibraryOf(row.format, row.analysisFile), was->second,
                                   rekordbox::readAnalysisFileCues(planned, a->analyzePath)
                                       .value_or(std::vector<domain::CuePoint>{}),
                                   "restore-metadata", domain::CueOriginLines::ContinueOnly, &*m_cueOrigins);
                } catch (const rekordbox::AnalysisFileUnreadable &) {
                    // No cue in it to record.
                }
            }
            std::string error;
            if (!local::writeAnlzFilesAllOrNothing(files, &error)) {
                return ChangeOutcome::failure(QStringLiteral("Could not put back the analysis files of %1: %2")
                                                  .arg(subject(), QString::fromStdString(error)));
            }
            for (auto &[analyzePath, cues] : cuesBefore) {
                const auto dat = datCues.find(analyzePath);
                const bool extGone = dat != datCues.end();
                std::vector<domain::CuePoint> onStick = extGone ? std::move(dat->second) : cues;
                noteCuesBeforePutBack(ctx, analyzePath, std::move(cues), std::move(onStick), extGone);
            }
            catalogs.invalidateWithOneLibraryMirror("rekordbox", pioneer);
            done.push_back(std::to_string(files.size()) + " analysis file(s) put back"
                           + (withoutItsCues ? ", without the cue points the backup's .EXT has: no cues in this save" : ""));
            if (withoutItsCues) {
                noteWithoutTheirCues(ctx, id(), subject(), stickRoot);
            }
        }
        for (const std::string &path : keptAsTheyAre) {
            done.push_back(path + " left as the stick has it: the backup did not keep it");
        }
        if (!pdbTempoRows.empty()) {
            if (!pdbRows->commit()) {
                return ChangeOutcome::failure(QString::fromStdString(pdbRows->notWrittenText(subject().toStdString())));
            }
            rekordboxSession->noteItemApplied();
            catalogs.invalidate("rekordbox", pioneer);
            done.push_back("export.pdb: tempo of " + std::to_string(pdbTempoRows.size()) + " row(s) put back");
        }
        if (!oneTempoRows.empty()) {
            ctx.backupOnce(onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            const int written = sharedOneLibraryWriter(ctx, pioneer).putBackTempoAndKey(oneTempoRows, oneValues);
            catalogs.invalidateWithOneLibraryMirror("onelibrary", pioneer);
            done.push_back("exportLibrary.db: tempo of " + std::to_string(written) + " row(s) put back");
        }
        if (tempoLeft > 0) {
            done.push_back(std::to_string(tempoLeft)
                           + " row(s) keep their tempo: it is not their grid's now, so it was set since");
        }
        std::map<std::int64_t, std::string> engineGrids;
        if (engineAnalysis) {
            auto &writer = engineAnalysisWriterFor(ctx, *engineSession, stickRoot);
            for (const std::int64_t row : m_engineRows) {
                const auto result = writer.putBackAnalysis(std::to_string(row), *engineAnalysis->analysis.engineColumns);
                using Outcome = engine::LibdjinteropEngineCueWriter::BackedUpAnalysisPutBack::Outcome;
                if (result.outcome != Outcome::Written && result.outcome != Outcome::AlreadyThere) {
                    return ChangeOutcome::failure(QStringLiteral("Engine's row %1 for %2 could not be given its "
                                                                 "backed-up analysis: %3")
                                                      .arg(row)
                                                      .arg(subject(), QString::fromStdString(result.reason)));
                }
                engineGrids[row] = writer.gridFingerprintOf(std::to_string(row));
                std::string kept;
                if (result.bpmLeft) {
                    kept = "its bpm";
                }
                if (result.keyLeft) {
                    kept += std::string(kept.empty() ? "its " : " and ") + "key";
                }
                done.push_back("Engine id " + std::to_string(row) + ": the analysis put back"
                               + (kept.empty() ? std::string() : " (" + kept + " kept as they are: set since)"));
            }
            engineSession->noteItemApplied();
            catalogs.invalidate("engine", m_enginePath.toStdString());
        }

        // The ledgers, after the commit: a library's grid stays Seabass's
        // only where the grid put back is the one recorded as its own.
        if (!key.empty()) {
            const auto *ledger = saveAnalysisLedger(ctx, stickRoot);
            const auto entry = ledger ? ledger->find(key) : local::AnalysisLedger::const_iterator{};
            if (ledger && entry != ledger->end()) {
                local::AnalysisLedgerEntry next = entry->second;
                for (const auto &[setKey, bytes] : datPutBack) {
                    const std::string grid =
                        rekordbox::pqtzGridFingerprint(rekordbox::AnlzFile::fromBytes(bytes, "the .DAT put back"));
                    if (grid != next.rekordboxGrid) {
                        next.rekordboxGrid.clear();
                    }
                }
                for (const auto &[row, grid] : engineGrids) {
                    if (grid != next.engineGrid) {
                        next.engineGrid.clear();
                    }
                }
                if (next.rekordboxGrid.empty() && next.engineGrid.empty()) {
                    forgetAnalysisAfterCommit(ctx, stickRoot, id(), key, Label);
                } else if (!(next.rekordboxGrid == entry->second.rekordboxGrid
                             && next.engineGrid == entry->second.engineGrid)) {
                    recordAnalysisAfterCommit(ctx, stickRoot, id(), next, Label);
                }
            }
            if (!engineGrids.empty()) {
                const auto &gridLedger = saveBeatGridLedger(ctx, stickRoot);
                const auto line = gridLedger.find(key);
                if (line != gridLedger.end()) {
                    bool same = true;
                    for (const auto &[row, grid] : engineGrids) {
                        same = same && grid == line->second;
                    }
                    if (!same) {
                        forgetGridInLedgerAfterCommit(ctx, stickRoot, id(), key);
                    }
                }
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }

    std::string line;
    for (const std::string &part : done) {
        line += (line.empty() ? "" : "; ") + part;
    }
    ctx.log().record(std::string(Label) + ": restored the backed-up beat grid and waveforms of " + name + ": " + line);
    noteRowsNotTold(ctx, subject(), besideNotTold);
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
