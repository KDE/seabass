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

bool there(const std::string &file)
{
    std::error_code missing;
    return fs::symlink_status(pathFromUtf8(file), missing).type() != fs::file_type::not_found;
}

std::string sibling(const std::string &dat, const char *extension)
{
    return dat.substr(0, dat.size() - 3) + extension;
}

const char *const Extensions[] = {"DAT", "EXT", "2EX"};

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
    for (const auto &fix : m_fixes) {
        for (const char *extension : Extensions) {
            const std::string old = pathToUtf8(pathFromUtf8(root) / pathFromUtf8(sibling(fix.oldDat, extension).substr(1)));
            if (there(old)) {
                targets.push_back({old, Label});
            }
        }
        const AnalysisFolderPlace place = placeForAnalysis(root, fix.trackPath, fix.oldDat, names);
        if (place.targetDat.empty()) {
            continue;
        }
        for (const char *extension : Extensions) {
            const std::string from = pathToUtf8(pathFromUtf8(root) / pathFromUtf8(sibling(fix.oldDat, extension).substr(1)));
            const std::string to = pathToUtf8(pathFromUtf8(root) / pathFromUtf8(sibling(place.targetDat, extension).substr(1)));
            std::error_code ec;
            const auto size = fs::file_size(pathFromUtf8(from), ec);
            if (there(to)) {
                targets.push_back({to, Label});
            } else if (!ec) {
                targets.push_back({to, Label, true, static_cast<std::uint64_t>(size)});
            }
        }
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

    struct Moved
    {
        const AnalysisFolderFix *fix;
        std::string newDat;
    };
    std::vector<Moved> moved;
    const auto names = libraryRowsNaming(pioneer);
    std::set<std::string> takenThisSave;
    try {
        // 1. Every new file written and flushed, before any row names it.
        for (const auto &fix : m_fixes) {
            const AnalysisFolderPlace place = placeForAnalysis(root, fix.trackPath, fix.oldDat, [&](const std::string &dat) {
                return names(dat) || takenThisSave.contains(dat);
            });
            if (!writeAnalysisAtPlace(ctx, Label, root, fix.trackPath, fix.oldDat, place, fix.choice)) {
                ++m_left;
                ctx.log().record(std::string(Label) + ": \"" + fix.name.toStdString() + "\" left in " + fix.oldDat + ": "
                                 + place.why);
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
            moved.push_back({&fix, place.targetDat});
        }
        if (moved.empty()) {
            return ChangeOutcome::leaveAlone();
        }

        // 2. The rows pointed at them.
        if (pdb) {
            bool edited = false;
            for (const auto &move : moved) {
                if (!move.fix->rekordbox) {
                    continue;
                }
                std::set<uint32_t> ofTrack;
                for (const uint32_t id : pdb->trackIdsWithFilePath(move.fix->trackPath)) {
                    ofTrack.insert(id);
                }
                int pointed = 0;
                for (const uint32_t id : pdb->trackIdsNamingAnalysisFile(move.fix->oldDat)) {
                    if (!ofTrack.contains(id)) {
                        continue;  // another track's row naming the same files: it keeps them
                    }
                    std::string refusal;
                    if (!pdb->setTrackAnalyzePath(id, move.newDat, &refusal)) {
                        return ChangeOutcome::failure(QStringLiteral("export.pdb cannot be pointed at %1 for \"%2\": %3")
                                                          .arg(QString::fromStdString(move.newDat), move.fix->name,
                                                               QString::fromStdString(refusal)));
                    }
                    ++pointed;
                    edited = true;
                }
                if (pointed == 0) {
                    return ChangeOutcome::failure(
                        QStringLiteral("export.pdb no longer has the entry of \"%1\" that names %2. Scan the stick again.")
                            .arg(move.fix->name, QString::fromStdString(move.fix->oldDat)));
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
        for (const auto &move : moved) {
            if (!move.fix->oneLibrary) {
                continue;
            }
            if (!oneLibraryWritten) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
                oneLibraryWritten = true;
            }
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            if (writer.setAnalysisPathOfTrack(pathToUtf8(pathFromUtf8(root) / pathFromUtf8(move.fix->trackPath.substr(1))),
                                              move.fix->oldDat, move.newDat) == 0) {
                return ChangeOutcome::failure(
                    QStringLiteral("exportLibrary.db no longer has the entry of \"%1\" that names %2. Scan the stick again.")
                        .arg(move.fix->name, QString::fromStdString(move.fix->oldDat)));
            }
        }

        // 3. The old files after the commit, where no row names them.
        for (const auto &move : moved) {
            queueOldAnalysisRemoval(ctx, Label, root, move.fix->oldDat, id());
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    m_moved = static_cast<int>(moved.size());
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
