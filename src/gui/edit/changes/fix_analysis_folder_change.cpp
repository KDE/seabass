// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/fix_analysis_folder_change.hpp"

#include <filesystem>
#include <set>
#include <stdexcept>

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *Label = "analysis-folder";

std::string exportPdbOf(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

}  // namespace

FixAnalysisFolderChange::FixAnalysisFolderChange(QString pioneerRoot, std::vector<AnalysisFolderFix> fixes)
    : m_pioneerRoot(std::move(pioneerRoot)),
      m_fixes(std::move(fixes))
{
}

QString FixAnalysisFolderChange::id() const
{
    return QStringLiteral("library-health:analysis-folder:") + m_pioneerRoot;
}

QString FixAnalysisFolderChange::description() const
{
    return m_fixes.size() == 1 ? QStringLiteral("Move the analysis of \"%1\" to the folder a player looks in").arg(m_fixes.front().name)
                               : QStringLiteral("Move the analysis of %1 tracks to the folders a player looks in").arg(m_fixes.size());
}

QStringList FixAnalysisFolderChange::formatsTouched() const
{
    bool rekordbox = false;
    bool oneLibrary = false;
    for (const auto &fix : m_fixes) {
        rekordbox = rekordbox || fix.rekordbox;
        oneLibrary = oneLibrary || fix.oneLibrary;
    }
    QStringList formats;
    if (rekordbox) {
        formats << QStringLiteral("rekordbox");
    }
    if (oneLibrary) {
        formats << QStringLiteral("onelibrary");
    }
    return formats;
}

std::string FixAnalysisFolderChange::stickRoot() const
{
    return infrastructure::paths::normalStickRootForCatalogPath(m_pioneerRoot.toStdString());
}

std::vector<BackupTarget> FixAnalysisFolderChange::filesToBackup(SaveContext &ctx) const
{
    (void)ctx;
    std::vector<BackupTarget> targets;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string root = stickRoot();
    if (formatsTouched().contains(QStringLiteral("rekordbox"))) {
        targets.push_back({exportPdbOf(pioneer), Label});
    }
    if (formatsTouched().contains(QStringLiteral("onelibrary"))) {
        targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
    }
    // The old files are kept for Undo; the new ones take room beside them
    // until the save has gone through, and a file at the new place that
    // is replaced is kept as well (#551, 4).
    const auto names = libraryRowsNaming(pioneer);
    const auto listed = libraryFilesListed(pioneer);
    for (const auto &fix : m_fixes) {
        const auto more = analysisMoveBackups(root, fix.oldDat, placeForAnalysis(root, fix.trackPath, fix.oldDat, names, listed), Label);
        targets.insert(targets.end(), more.begin(), more.end());
    }
    return targets;
}

ChangeOutcome FixAnalysisFolderChange::apply(SaveContext &ctx)
{
    m_moved = 0;
    m_left = 0;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string root = stickRoot();
    const bool rekordbox = formatsTouched().contains(QStringLiteral("rekordbox"));

    // export.pdb first: one that commit() would refuse moves nothing.
    FormatWriteSession *session = nullptr;
    std::optional<infrastructure::rekordbox::PdbRowWriter> pdb;
    if (rekordbox) {
        session = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, Label);
        pdb.emplace(exportPdbOf(session->writeRoot()));
        if (!pdb->readsBackAsItCame()) {
            return ChangeOutcome::failure(QString::fromStdString(pdb->notWrittenText("the analysis folders")));
        }
    }
    const bool oneLibrary = formatsTouched().contains(QStringLiteral("onelibrary"));

    // A song left where it is: said in the summary, with why, as well as
    // the log (#551 review, M2, S3, S8).
    const auto leave = [&](const AnalysisFolderFix &fix, const std::string &why) {
        ++m_left;
        ctx.log().record(std::string(Label) + ": \"" + fix.name.toStdString() + "\" left in " + fix.oldDat + ": " + why);
        ctx.addSummaryNote(QStringLiteral("\"%1\": its analysis stays in %2: %3.")
                               .arg(fix.name, QString::fromStdString(fix.oldDat.substr(0, fix.oldDat.find_last_of('/'))),  // path-ok: a stick path
                                    QString::fromStdString(why)));
    };

    struct Moved
    {
        const AnalysisFolderFix *fix;
        std::string newDat;
        AnalysisSetDigests copied;  // of the bytes written as newDat's set
        std::vector<uint32_t> pdbIds;  // the rows of the track naming the old files, pointed at the new ones
        std::vector<std::int64_t> oneLibraryIds;
    };
    std::vector<Moved> moved;
    const auto names = libraryRowsNaming(pioneer);
    const auto listed = libraryFilesListed(pioneer);
    std::set<std::string> takenThisSave;
    try {
        // 0. The rows of each song that name its old files, as they are
        //    now: an earlier change of this save may have pointed them
        //    elsewhere, or removed them. A song none names any more is
        //    left alone, before anything of it is written (#551 review, S3).
        for (const auto &fix : m_fixes) {
            Moved move{&fix, {}, {}, {}};
            if (pdb && fix.rekordbox) {
                std::set<uint32_t> ofTrack;
                for (const uint32_t id : pdb->trackIdsWithFilePath(fix.trackPath)) {
                    ofTrack.insert(id);
                }
                for (const uint32_t id : pdb->trackIdsNamingAnalysisFile(fix.oldDat)) {
                    if (ofTrack.contains(id)) {
                        move.pdbIds.push_back(id);  // another track's row naming the same files keeps them
                    }
                }
            }
            if (oneLibrary && fix.oneLibrary) {
                move.oneLibraryIds = sharedOneLibraryWriter(ctx, pioneer)
                                         .rowsOfTrackNamingAnalysis(pathToUtf8(pathFromUtf8(root) / pathFromUtf8(fix.trackPath.substr(1))),
                                                                    fix.oldDat);
            }
            if (move.pdbIds.empty() && move.oneLibraryIds.empty()) {
                // The look named them: an earlier change of this save moved
                // the analysis (a relink), or the entry changed since the
                // scan (#551 review, M5, m11). Nothing of the song stays
                // behind for this one.
                ++m_left;
                ctx.log().record(std::string(Label) + ": \"" + fix.name.toStdString() + "\": no entry names " + fix.oldDat
                                 + " any more: nothing left to move");
                ctx.addSummaryNote(QStringLiteral("\"%1\": nothing was left to move: its entry no longer names "
                                                  "the old analysis files.")
                                       .arg(fix.name));
                continue;
            }

            // 1. Every new file written and flushed, before any row names it.
            const AnalysisFolderPlace place = placeForAnalysis(
                root, fix.trackPath, fix.oldDat, [&](const std::string &dat) { return names(dat) || takenThisSave.contains(dat); },
                listed);
            if (!writeAnalysisAtPlace(ctx, Label, root, fix.trackPath, fix.oldDat, place, fix.choice, &move.copied)) {
                leave(fix, place.why);
                continue;
            }
            takenThisSave.insert(place.targetDat);
            if (place.kind == AnalysisFolderPlace::Kind::Conflict) {
                ctx.addSummaryNote(QStringLiteral("\"%1\": the other copy of its analysis, %2, was replaced by the one "
                                                  "the library names, and is in this save's backup.")
                                       .arg(fix.name, QString::fromStdString(place.targetDat)));
            }
            ctx.log().record(std::string(Label) + ": \"" + fix.name.toStdString() + "\": " + fix.oldDat + " written as "
                             + place.targetDat + (place.why.empty() ? std::string() : " (" + place.why + ")"));
            move.newDat = place.targetDat;
            moved.push_back(std::move(move));
        }
        if (moved.empty()) {
            return ChangeOutcome::leaveAlone();
        }

        // 2. The rows pointed at them.
        if (pdb) {
            bool edited = false;
            for (const auto &move : moved) {
                for (const uint32_t id : move.pdbIds) {
                    std::string refusal;
                    if (!pdb->setTrackAnalyzePath(id, move.newDat, &refusal)) {
                        return ChangeOutcome::failure(QStringLiteral("export.pdb cannot be pointed at %1 for \"%2\": %3")
                                                          .arg(QString::fromStdString(move.newDat), move.fix->name,
                                                               QString::fromStdString(refusal)));
                    }
                    edited = true;
                }
            }
            if (edited) {
                if (!pdb->commit()) {
                    return ChangeOutcome::failure(QString::fromStdString(pdb->notWrittenText("the analysis folders")));
                }
                session->noteItemApplied();
            }
        }
        bool oneLibraryWritten = false;
        for (auto &move : moved) {
            if (move.oneLibraryIds.empty()) {
                continue;
            }
            if (!oneLibraryWritten) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
                oneLibraryWritten = true;
            }
            std::vector<std::int64_t> pointed;
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            if (writer.setAnalysisPathOfTrack(pathToUtf8(pathFromUtf8(root) / pathFromUtf8(move.fix->trackPath.substr(1))),
                                              move.fix->oldDat, move.newDat, &pointed) == 0) {
                return ChangeOutcome::failure(
                    QStringLiteral("exportLibrary.db no longer has the entry of \"%1\" that names %2. Scan the stick again.")
                        .arg(move.fix->name, QString::fromStdString(move.fix->oldDat)));
            }
            move.oneLibraryIds = std::move(pointed);
        }

        // Changes after this one in the save find the analysis where the
        // rows name it now (#551 review, M1).
        for (const auto &move : moved) {
            analysisPathsRepointed(ctx, m_pioneerRoot, move.pdbIds, move.oneLibraryIds, move.newDat);
        }

        // 3. The old files after the commit, where no row names them.
        for (const auto &move : moved) {
            queueOldAnalysisRemoval(ctx, Label, root, move.fix->oldDat, id(), move.copied);
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    m_moved = static_cast<int>(moved.size());
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
