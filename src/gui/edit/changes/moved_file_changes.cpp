// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/product_names.hpp"

#include <algorithm>
#include <functional>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/use_cases/find_accent_respellings.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "gui/unsupported_schema.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/cleanup/stick_containment.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *MoveLabel = "moved-files";
constexpr const char *RelinkLabel = "moved-files-relink";

std::string basenameOf(const std::string &path)
{
    return pathToUtf8(pathFromUtf8(path).filename());
}

QString nameOf(const domain::MovedFileFinding &finding)
{
    const std::string title = finding.title();
    return QString::fromStdString(title.empty() ? basenameOf(finding.expectedPath) : title);
}

// The catalogs this finding has rows in, as formatsTouched() lists them.
QStringList formatsOf(const domain::MovedFileFinding &finding)
{
    QStringList formats;
    for (const auto &row : finding.rows) {
        const QString format = QString::fromStdString(row.format);
        if (!formats.contains(format)) {
            formats << format;
        }
    }
    return formats;
}

// The ledgers' and kept analyses' key of a file on the stick (its path
// from the stick's root, normalized), empty when it has none.
std::string trackKeyOf(const std::string &file, const std::string &stickRoot)
{
    return stickRoot.empty() ? std::string() : analysisLedgerKeyOf(file, stickRoot);
}

// What Seabass keeps of a track by its key: rekordbox's kept analysis and
// its record, and the player's kept analysis; the places only, there or not.
std::vector<std::string> keptFilesOf(const std::string &stickRoot, const std::string &key)
{
    std::vector<std::string> files;
    for (const std::string &kept : {keptRekordboxAnalysisFileOf(stickRoot, key),
                                    keptRekordboxRecordFileOf(stickRoot, key), keptEngineAnalysisFileOf(stickRoot, key)}) {
        if (!kept.empty()) {
            files.push_back(kept);
        }
    }
    return files;
}

// The kept files a relink carries from the old keys to the new one, each
// old key's beside the new key's. One list for the backup and for Free Up
// Space (#471), so the two cannot drift apart.
std::vector<std::string> keptFilesCarried(const std::string &stickRoot, const std::vector<std::string> &oldKeys,
                                          const std::string &newKey)
{
    std::vector<std::string> files;
    if (newKey.empty()) {
        return files;
    }
    for (const std::string &oldKey : oldKeys) {
        for (const std::string &kept :
             {keptRekordboxAnalysisFileOf(stickRoot, oldKey), keptRekordboxAnalysisFileOf(stickRoot, newKey),
              keptRekordboxRecordFileOf(stickRoot, oldKey), keptRekordboxRecordFileOf(stickRoot, newKey),
              keptEngineAnalysisFileOf(stickRoot, oldKey), keptEngineAnalysisFileOf(stickRoot, newKey)}) {
            if (!kept.empty()) {
                files.push_back(kept);
            }
        }
    }
    return files;
}

bool existsAt(const std::string &file)
{
    std::error_code ec;
    return !file.empty() && fs::exists(pathFromUtf8(file), ec);
}

// The save's store of the player's kept analyses, the one Beat Grids &
// Waveforms and Analyse again write through (the same key, so one store
// for the save): every file it creates, replaces or removes backed up
// first, or noted absent, and protected for the change.
infrastructure::local::StickKeptEngineAnalysisStore &saveKeptEngineStore(SaveContext &ctx, const std::string &stickRoot)
{
    return ctx.shared<infrastructure::local::StickKeptEngineAnalysisStore>(
        "beat-grids:kept:" + application::normalizedPathKey(stickRoot), [&]() {
            auto made = std::make_unique<infrastructure::local::StickKeptEngineAnalysisStore>(pathFromUtf8(stickRoot));
            made->setBeforeChange([&ctx](const std::string &file) {
                BackupTarget target;
                target.file = file;
                target.label = RelinkLabel;
                target.removeOnRestoreIfAbsent = true;
                ctx.backupAllNow({target});
                ctx.protectForThisChange(file);
            });
            return made;
        });
}

}  // namespace

QString movedFileChangeId(const std::string &expectedPath)
{
    return "moved-file:" + QString::fromStdString(application::normalizedPathKey(expectedPath));
}

std::string rekordboxPathOnStick(const std::string &pioneerRoot, const std::string &filePath)
{
    // From the strings, as OneLibrary's setTrackPath() stores the same
    // file (#187): through fs::relative() a link inside the stick gave
    // its target's spelling here and the link's there.
    // Empty off the stick: a full path stored in a row would point the
    // player at nothing, so the callers refuse instead.
    return infrastructure::paths::spellingBelowStickRoot(
               infrastructure::paths::normalStickRootForCatalogPath(pioneerRoot), filePath)
        .value_or(std::string());
}

namespace
{

// "/Contents/..." as the filesystem spells `filePath` below the stick:
// the disk's letters on a disk that does not tell case apart, a link's
// target where links are followed. Only a lookup's second try (see
// rekordboxLookupSpellings); never stored.
std::string diskPathOnStick(const std::string &pioneerRoot, const std::string &filePath)
{
    std::error_code ec;
    const auto relative = fs::relative(pathFromUtf8(filePath), pathFromUtf8(pioneerRoot).parent_path(), ec);
    return ec || relative.empty() ? filePath : "/" + pathToGenericUtf8(relative);
}

}  // namespace

std::vector<std::string> rekordboxLookupSpellings(const std::string &pioneerRoot, const std::string &filePath)
{
    std::vector<std::string> spellings;
    const auto own = pathFromUtf8(filePath).lexically_normal().lexically_relative(
        pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneerRoot)));
    const std::string text = pathToGenericUtf8(own);
    if (!text.empty() && text != "." && text.rfind("..", 0) != 0) {
        spellings.push_back("/" + text);
    }
    const std::string disk = diskPathOnStick(pioneerRoot, filePath);
    if (spellings.empty() || spellings.front() != disk) {
        spellings.push_back(disk);
    }
    return spellings;
}

std::string relinkRefusalFor(const QString &pioneerRoot, const domain::MovedFileFinding &finding,
                             const std::string &newPath)
{
    bool rekordbox = false;
    bool oneLibrary = false;
    for (const auto &row : finding.rows) {
        rekordbox = rekordbox || row.format == "rekordbox";
        oneLibrary = oneLibrary || row.format == "onelibrary";
    }
    if (!rekordbox && !oneLibrary) {
        return {};  // Engine takes any path
    }
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string stored = rekordboxPathOnStick(pioneer, newPath);
    if (stored.empty()) {
        // Both store the path below the stick; OneLibrary's setTrackPath()
        // refuses one beside it too (#187).
        return "\"" + newPath + "\" is not on the stick, and the stick's catalogs can only point at a file on it";
    }
    if (!rekordbox) {
        return {};  // OneLibrary takes any path on the stick
    }
    const std::string name = basenameOf(newPath);
    for (unsigned char c : stored) {
        if (c >= 0x80) {
            return "export.pdb takes only plain ASCII in a track's path, and \"" + stored + "\" is not";
        }
    }
    try {
        const infrastructure::rekordbox::PdbRowWriter pdb(exportPdbOf(pioneer));
        for (const auto &row : finding.rows) {
            if (row.format != "rekordbox") {
                continue;
            }
            const auto capacity = pdb.trackPathCapacity(static_cast<uint32_t>(std::stoul(row.sourceId)));
            if (!capacity) {
                return "this track's path fields in export.pdb cannot be written in place";
            }
            // Exactly, as setTrackFilePath() writes it: see its comment.
            if (stored.size() != capacity->filePath) {
                return infrastructure::rekordbox::trackPathLengthRefusal("path", stored.size(), capacity->filePath);
            }
            if (name.size() != capacity->filename) {
                return infrastructure::rekordbox::trackPathLengthRefusal("file name", name.size(),
                                                                         capacity->filename);
            }
        }
    } catch (const std::exception &e) {
        return std::string("export.pdb could not be read: ") + e.what();
    }
    return {};
}

// ---- Repair A ----------------------------------------------------------

RelocateMovedFileChange::RelocateMovedFileChange(domain::MovedFileFinding finding, domain::Track file,
                                                 QString libraryPath)
    : m_finding(std::move(finding)), m_file(std::move(file)), m_libraryPath(std::move(libraryPath))
{
    Q_ASSERT_X(!m_libraryPath.isEmpty(), "RelocateMovedFileChange", "made without the library it repairs");
}

QStringList RelocateMovedFileChange::stickPlacesNeeded() const
{
    QStringList places{QString::fromStdString(m_file.filePath)};
    const std::string root = m_libraryPath.isEmpty()
        ? std::string()
        : infrastructure::paths::normalStickRootForCatalogPath(m_libraryPath.toStdString());
    std::set<std::string> keys;
    const auto add = [&](const std::string &file) {
        if (const std::string key = trackKeyOf(file, root); !key.empty()) {
            keys.insert(key);
        }
    };
    add(m_finding.expectedPath);
    for (const auto &row : m_finding.rows) {
        add(row.filePath);
    }
    for (const std::string &key : keys) {
        for (const std::string &kept : keptFilesOf(root, key)) {
            places << QString::fromStdString(kept);
        }
    }
    return places;
}

QString RelocateMovedFileChange::id() const
{
    return movedFileChangeId(m_finding.expectedPath);
}

QString RelocateMovedFileChange::owner() const
{
    return QStringLiteral("library-health");
}

QString RelocateMovedFileChange::description() const
{
    return QStringLiteral("Move \"%1\" back to %2")
        .arg(nameOf(m_finding), QString::fromStdString(m_finding.expectedPath));
}

QString RelocateMovedFileChange::subject() const
{
    return nameOf(m_finding);
}

QString RelocateMovedFileChange::unit() const
{
    return QStringLiteral("files");
}

QString RelocateMovedFileChange::verb() const
{
    return QStringLiteral("moved back");
}

// No catalog is written: the three stay level because the file goes
// where they all already point.
QStringList RelocateMovedFileChange::formatsTouched() const
{
    return {};
}

ChangeOutcome RelocateMovedFileChange::apply(SaveContext &ctx)
{
    const fs::path from = pathFromUtf8(m_file.filePath);
    const fs::path to = pathFromUtf8(m_finding.expectedPath);
    const std::string label = MoveLabel;
    std::error_code ec;
    if (fs::is_regular_file(to, ec)) {
        // Something is there again: the catalogs resolve, whatever it is,
        // and the next scan says whether it is the file.
        ctx.log().record(label + ": a file is at " + m_finding.expectedPath + " again; nothing moved");
        return ChangeOutcome::skip();
    }
    if (fs::exists(to, ec) || ec) {
        return ChangeOutcome::failure(
            QStringLiteral("Something that is not a file is at %1, so the file cannot be moved back there.")
                .arg(QString::fromStdString(m_finding.expectedPath)));
    }
    if (!fs::is_regular_file(from, ec)) {
        ctx.log().record(label + ": " + m_file.filePath + " is no longer there; nothing moved");
        return ChangeOutcome::skip();
    }
    // The file the scan matched, not another put at its path since: the
    // size is what made the match.
    const std::uintmax_t size = fs::file_size(from, ec);
    if (!ec && m_file.fileSizeBytes > 0 && size != m_file.fileSizeBytes) {
        return ChangeOutcome::failure(QStringLiteral("%1 has changed since the scan (%2 bytes, the scan saw %3), "
                                                     "so it is not moved. Run the check again.")
                                          .arg(QString::fromStdString(m_file.filePath))
                                          .arg(static_cast<qulonglong>(size))
                                          .arg(static_cast<qulonglong>(m_file.fileSizeBytes)));
    }
    // Moving back renames inside the stick and may make the folder the
    // catalogs expect. In a library whose Contents is a link to the music
    // folder on the computer, both would happen in the user's own folder
    // (#179). So the file and the folder it goes into must be the stick's
    // own, by the rule Free Up Space deletes by.
    {
        using infrastructure::cleanup::FoldersOnTheWay;
        const std::string root = ctx.stickRoot();
        const FoldersOnTheWay fromWay = infrastructure::cleanup::foldersOnTheWay(m_file.filePath, root);
        if (fromWay != FoldersOnTheWay::SticksOwn) {
            return ChangeOutcome::failure(
                QStringLiteral("%1 is not moved back, because %2.")
                    .arg(QString::fromStdString(m_file.filePath),
                         QString::fromStdString(infrastructure::cleanup::whyNotTheSticksOwn(fromWay))));
        }
        // The folder it goes into may not be there yet: the deepest one on
        // the way that is there is checked, and what is made goes in it.
        fs::path there = to.parent_path();
        for (;;) {
            std::error_code kindEc;
            if (infrastructure::folderKind(there, kindEc) != infrastructure::FolderKind::Other || kindEc) {
                break;
            }
            std::error_code existsEc;
            if (fs::exists(infrastructure::longPathSafe(there), existsEc) || existsEc) {
                break;  // a file where a folder should be: checked, and refused below
            }
            const fs::path up = there.parent_path();
            if (there.empty() || up == there) {
                break;
            }
            there = up;
        }
        const FoldersOnTheWay toWay = infrastructure::cleanup::foldersOnTheWay(pathToUtf8(there / "x"), root);
        if (toWay != FoldersOnTheWay::SticksOwn) {
            return ChangeOutcome::failure(
                QStringLiteral("Nothing is moved back to %1, because %2.")
                    .arg(QString::fromStdString(m_finding.expectedPath),
                         QString::fromStdString(infrastructure::cleanup::whyNotTheSticksOwn(toWay))));
        }
    }
    // The folder the catalogs expect may be the thing that was renamed.
    // Making it again is part of putting the file back; Undo leaves it
    // standing, empty, which no catalog minds.
    if (!fs::is_directory(to.parent_path(), ec)) {
        infrastructure::paths::makeFolderOnStick(to.parent_path(), {}, ec);
        if (ec) {
            return ChangeOutcome::failure(QStringLiteral("Could not make the folder %1: %2")
                                              .arg(pathToQString(to.parent_path()),
                                                   QString::fromStdString(ec.message())));
        }
        ctx.log().record(label + ": made the folder " + pathToUtf8(to.parent_path()));
    }
    // Noted before the move (see SaveContext::noteMoved), so Undo and a
    // failed save know to move it back. With the libraries that name the
    // place, which is why it goes there: Undo leaves them as they were, but
    // not one that has come to name it since (#645).
    std::vector<application::LibraryNamingPlace> naming;
    for (const QString &format : formatsOf(m_finding)) {
        const std::string library = format.toStdString();
        naming.push_back({library, databaseAsItIs(libraryDatabaseOf(library, ctx.stickRoot()))});
    }
    ctx.noteMoved(m_file.filePath, m_finding.expectedPath, label, naming);
    if (!infrastructure::retryWhileOpen(m_file.filePath, [&] {
            infrastructure::renameEntry(from, to, ec);
            return !ec;
        })) {
        return ChangeOutcome::failure(QStringLiteral("Could not move %1 to %2%3: %4")
                                          .arg(QString::fromStdString(m_file.filePath),
                                               QString::fromStdString(m_finding.expectedPath),
                                               QString::fromStdString(infrastructure::lastReplaceNote()),
                                               QString::fromStdString(ec.message())));
    }
    // On the stick before a library of this save may name it there.
    infrastructure::fsyncDirectoriesContaining({m_finding.expectedPath, m_file.filePath});
    ctx.log().record(label + ": moved " + m_file.filePath + " back to " + m_finding.expectedPath + " (\""
                     + m_finding.title() + "\")");
    return ChangeOutcome::success();
}

// ---- Repair B ----------------------------------------------------------

RelinkMovedFileChange::RelinkMovedFileChange(QString pioneerRoot, QString enginePath,
                                             domain::MovedFileFinding finding, domain::Track file)
    : m_pioneerRoot(std::move(pioneerRoot)),
      m_enginePath(std::move(enginePath)),
      m_finding(std::move(finding)),
      m_file(std::move(file))
{
}

QString RelinkMovedFileChange::id() const
{
    return movedFileChangeId(m_finding.expectedPath);
}

QString RelinkMovedFileChange::owner() const
{
    return QStringLiteral("library-health");
}

QString RelinkMovedFileChange::description() const
{
    return QStringLiteral("Point the %1 entries for \"%2\" at %3")
        .arg(formatsOf(m_finding).join(QStringLiteral(", ")), nameOf(m_finding),
             QString::fromStdString(m_file.filePath));
}

QString RelinkMovedFileChange::subject() const
{
    return nameOf(m_finding);
}

QString RelinkMovedFileChange::unit() const
{
    return QStringLiteral("tracks");
}

QString RelinkMovedFileChange::verb() const
{
    return QStringLiteral("relinked");
}

QStringList RelinkMovedFileChange::formatsTouched() const
{
    return formatsOf(m_finding);
}

bool RelinkMovedFileChange::has(const std::string &format) const
{
    for (const auto &row : m_finding.rows) {
        if (row.format == format) {
            return true;
        }
    }
    return false;
}

// The analysis set a relink carries to the folder the new path gives
// (#551): the one export.pdb's row names, else OneLibrary's, when it is not
// in that folder already. Players look for it there, so a track relinked
// with its analysis left behind plays without waveform or beat grid. Empty
// when there is none to carry.
std::string RelinkMovedFileChange::analysisToCarry(const std::string &newStickPath) const
{
    std::string dat;
    for (const char *format : {"rekordbox", "onelibrary"}) {
        for (const auto &row : m_finding.rows) {
            if (dat.empty() && row.format == format && !row.analysisFile.empty()) {
                dat = row.analysisFile;
            }
        }
    }
    if (dat.empty() || newStickPath.empty() || analysisInItsFolder(dat, newStickPath)) {
        return {};
    }
    return dat;
}

std::string RelinkMovedFileChange::newStickPath() const
{
    const std::string relative = application::stickRelativePathOf(m_file.filePath, stickRoot());
    return relative.empty() ? std::string() : "/" + relative;
}

std::vector<BackupTarget> RelinkMovedFileChange::filesToBackup(SaveContext &ctx) const
{
    (void)ctx;
    std::vector<BackupTarget> targets;
    const std::string pioneer = m_pioneerRoot.toStdString();
    if (has("rekordbox") && !pioneer.empty()) {
        targets.push_back({exportPdbOf(pioneer), RelinkLabel});
    }
    if (has("onelibrary") && !pioneer.empty()) {
        targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), RelinkLabel});
    }
    if (has("engine") && !m_enginePath.isEmpty()) {
        targets.push_back({engineDbOf(m_enginePath.toStdString()), RelinkLabel});
    }
    // What Seabass keeps about the track by its path: the kept analyses
    // and the two ledgers' lines, carried to its new name in apply(). Each
    // kept file noted absent where it is not there, so Undo takes a new
    // one away; the ledgers only where they are on the stick.
    const std::string root = stickRoot();
    const std::string newKey = trackKeyOf(m_file.filePath, root);
    if (!newKey.empty()) {
        for (const std::string &kept : keptFilesCarried(root, oldKeys(), newKey)) {
            targets.push_back({kept, RelinkLabel, true});
        }
        for (const std::string &oldKey : oldKeys()) {
            for (const std::string &key : {oldKey, newKey}) {
                const fs::path origins = infrastructure::local::cueOriginsFile(pathFromUtf8(root), key);
                if (const auto target = cueOriginsBackupTargetAt(pathToUtf8(origins), RelinkLabel)) {
                    targets.push_back(*target);
                }
            }
        }
        if (const auto ledger = analysisLedgerBackupTarget(root, RelinkLabel); ledger && existsAt(ledger->file)) {
            targets.push_back(*ledger);
        }
        if (const std::string grids = beatGridLedgerFileOf(root); existsAt(grids)) {
            targets.push_back({grids, RelinkLabel, true});
        }
    }
    // The analysis carried to the new path's folder: the old files and the
    // new ones, as the analysis folder repair backs them up.
    if ((has("rekordbox") || has("onelibrary")) && !pioneer.empty()) {
        const std::string path = newStickPath();
        if (const std::string dat = analysisToCarry(path); !dat.empty()) {
            try {
                const auto more = analysisMoveBackups(
                    root, dat,
                    placeForAnalysis(root, path, dat, libraryRowsNaming(pioneer), libraryFilesListed(pioneer),
                                     "/" + application::stickRelativePathOf(m_finding.expectedPath, root)),
                    RelinkLabel);
                targets.insert(targets.end(), more.begin(), more.end());
            } catch (const std::exception &) {
                // apply() looks again, and leaves the analysis where it is
                // when it cannot tell.
            }
        }
    }
    return targets;
}

QStringList RelinkMovedFileChange::stickPlacesNeeded() const
{
    QStringList places{QString::fromStdString(m_file.filePath)};
    const std::string root = stickRoot();
    for (const std::string &kept : keptFilesCarried(root, oldKeys(), trackKeyOf(m_file.filePath, root))) {
        places << QString::fromStdString(kept);
    }
    return places;
}

std::string RelinkMovedFileChange::stickRoot() const
{
    const QString any = m_pioneerRoot.isEmpty() ? m_enginePath : m_pioneerRoot;
    return any.isEmpty() ? std::string() : infrastructure::paths::normalStickRootForCatalogPath(any.toStdString());
}

std::vector<std::string> RelinkMovedFileChange::oldKeys() const
{
    const std::string root = stickRoot();
    const std::string newKey = trackKeyOf(m_file.filePath, root);
    std::set<std::string> keys;
    const auto add = [&](const std::string &file) {
        if (const std::string key = trackKeyOf(file, root); !key.empty() && key != newKey) {
            keys.insert(key);
        }
    };
    add(m_finding.expectedPath);
    for (const auto &row : m_finding.rows) {
        add(row.filePath);
    }
    return {keys.begin(), keys.end()};
}

void RelinkMovedFileChange::carryTrackRecords(SaveContext &ctx, bool rekordboxPointed, bool enginePointed,
                                              const std::string &engineWriteRoot, std::vector<std::string> &said)
{
    const std::string root = stickRoot();
    const std::string newKey = trackKeyOf(m_file.filePath, root);
    if (newKey.empty()) {
        return;
    }
    using RekordboxStatus = infrastructure::local::KeptRekordboxAnalysisLookup::Status;
    using RecordStatus = infrastructure::local::KeptRekordboxRecordLookup::Status;
    using EngineStatus = application::KeptEngineAnalysisLookup::Status;
    const std::string stickPath = "/" + application::stickRelativePathOf(m_file.filePath, root);
    // Best effort, each on its own: nothing here fails the relink, which
    // is the repair the person asked for. What cannot be carried stays
    // where it is, and the log says so.
    const auto tryTo = [&](const std::string &what, const std::function<void()> &step) {
        try {
            step();
        } catch (const std::exception &e) {
            said.push_back(what + " could not be carried and stays under the old name (" + e.what() + ")");
        }
    };
    for (const std::string &oldKey : oldKeys()) {
        if (rekordboxPointed) {
            tryTo("rekordbox's kept analysis", [&]() {
                auto &store = saveKeptRekordboxStore(ctx, root);
                const auto found = store.find(oldKey);
                if (found.status == RekordboxStatus::Damaged) {
                    said.push_back("rekordbox's kept analysis under the old name cannot be read and stays there ("
                                   + found.error + ")");
                    return;
                }
                if (found.status != RekordboxStatus::Found) {
                    return;
                }
                if (store.find(newKey).status != RekordboxStatus::None) {
                    // Two kept originals for one name: the one kept for
                    // the name stays, and the other is not deleted.
                    said.push_back("rekordbox's analysis is kept under the new name already, and that one stays; the "
                                   "one kept under the old name stays where it is");
                    return;
                }
                // The pair goes together or not at all: an entry without a
                // record that can be read stays where it is.
                const auto record = store.findRecord(oldKey);
                if (record.status != RecordStatus::Found) {
                    said.push_back("the record beside rekordbox's kept analysis under the old name "
                                   + (record.status == RecordStatus::None ? std::string("is missing")
                                                                          : "cannot be read (" + record.error + ")")
                                   + ", so both stay there");
                    return;
                }
                infrastructure::local::KeptRekordboxAnalysis entry = found.entry;
                entry.pathKey = newKey;
                entry.stickPath = stickPath;
                infrastructure::local::KeptRekordboxRecord next = record.record;
                next.pathKey = newKey;
                // Half carried is not carried: an entry written under the
                // new name whose record then fails goes again, and the old
                // pair stays as it is.
                try {
                    store.keep(entry, next);
                    const auto back = store.findRecord(newKey);
                    if (back.status != RecordStatus::Found || !(back.record == next)) {
                        throw std::runtime_error("its record under the new name does not read back as it was written");
                    }
                } catch (...) {
                    try {
                        store.drop(newKey);
                    } catch (const std::exception &) {
                        // drop() takes the entry first: what is left is a
                        // record without an entry, which holds no analysis.
                    }
                    throw;
                }
                store.drop(oldKey);
                said.push_back("rekordbox's kept analysis carried to the new name");
            });
        }
        if (enginePointed) {
            tryTo("the player's kept analysis", [&]() {
                auto &store = saveKeptEngineStore(ctx, root);
                const auto found = store.find(oldKey);
                if (found.status == EngineStatus::Damaged) {
                    said.push_back("the player's kept analysis under the old name cannot be read and stays there ("
                                   + found.error + ")");
                    return;
                }
                if (found.status != EngineStatus::Found) {
                    return;
                }
                if (store.find(newKey).status != EngineStatus::None) {
                    said.push_back("the player's analysis is kept under the new name already, and that one stays; the "
                                   "one kept under the old name stays where it is");
                    return;
                }
                application::KeptEngineAnalysis entry = found.entry;
                entry.pathKey = newKey;
                // The row's Track.path as the relink left it, which the
                // entry is recognised by.
                for (const auto &[id, path] : infrastructure::engine::engineTrackPaths(engineWriteRoot)) {
                    if (id == entry.trackId) {
                        entry.trackFile = path;
                    }
                }
                // Believed only once it reads back, as rekordbox's pair is:
                // the old entry goes only then.
                try {
                    store.keep(entry);
                    const auto back = store.find(newKey);
                    if (back.status != EngineStatus::Found || !(back.entry == entry)) {
                        throw std::runtime_error("it does not read back under the new name as it was written");
                    }
                } catch (...) {
                    try {
                        store.drop(newKey);
                    } catch (const std::exception &) {
                    }
                    throw;
                }
                store.drop(oldKey);
                said.push_back("the player's kept analysis carried to the new name");
            });
            // The line as the ledger has it when this change's turn comes
            // after the commit, a line this save recorded included.
            renameGridInLedgerAfterCommit(ctx, root, id(), oldKey, newKey);
        }
        renameAnalysisAfterCommit(ctx, root, id(), oldKey, newKey, RelinkLabel);
    }
}

ChangeOutcome RelinkMovedFileChange::apply(SaveContext &ctx)
{
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    const std::string label = RelinkLabel;
    const std::string &oldPath = m_finding.expectedPath;
    const std::string &newPath = m_file.filePath;
    const fs::path file = pathFromUtf8(newPath);
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        ctx.log().record(label + ": " + newPath + " is no longer there; nothing pointed at it");
        return ChangeOutcome::skip();
    }
    // The file the scan matched, as repair A checks it: the size is what
    // made the match, and a catalog pointed at another file is a track
    // that plays the wrong audio.
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return ChangeOutcome::failure(QStringLiteral("Could not tell whether %1 has changed since the scan (%2), so "
                                                     "no library is pointed at it.")
                                          .arg(QString::fromStdString(newPath), QString::fromStdString(ec.message())));
    }
    if (m_file.fileSizeBytes > 0 && size != m_file.fileSizeBytes) {
        return ChangeOutcome::failure(QStringLiteral("%1 has changed since the scan (%2 bytes, the scan saw %3), "
                                                     "so no library is pointed at it. Run the check again.")
                                          .arg(QString::fromStdString(newPath))
                                          .arg(static_cast<qulonglong>(size))
                                          .arg(static_cast<qulonglong>(m_file.fileSizeBytes)));
    }

    // Each catalog's rows by the spelling of THOSE rows: the finding groups
    // rows by normalizedPathKey, so its own expectedPath is only the first
    // row's spelling, and export.pdb and Engine look a path up byte for
    // byte. How many rows each spelling has, to find every one of them.
    std::map<std::string, std::map<std::string, size_t>> spellings;  // format -> spelling -> rows
    std::set<std::string> oldPaths{oldPath};
    for (const auto &row : m_finding.rows) {
        ++spellings[row.format][row.filePath];
        oldPaths.insert(row.filePath);
    }
    // And the file is still missing where they point: one back there
    // again resolves them already, and pointing them away from it would
    // break a track that works.
    infrastructure::paths::FolderNames oldFolders;
    for (const std::string &old : oldPaths) {
        using Answer = infrastructure::paths::IsItGone::Answer;
        const auto looked = infrastructure::lookAt(pathFromUtf8(old));
        // A name this Mac cannot open reads as not there (#477), and the file
        // may be there with an accented letter written another way.
        const auto gone = looked.notThere() ? infrastructure::paths::isItGone(old, stickRoot(), oldFolders)
                                            : infrastructure::paths::IsItGone{};
        const bool unsure = looked.notThere() && gone.answer != Answer::Gone && gone.answer != Answer::There
            && !(gone.answer == Answer::OtherName && pathFromUtf8(gone.other) == pathFromUtf8(newPath));
        if (looked.cannotTell() || unsure) {
            return ChangeOutcome::failure(QStringLiteral("Whether %1 is there cannot be told, so the library is not "
                                                         "pointed away from it. Check the stick, then run the check "
                                                         "again.")
                                              .arg(QString::fromStdString(old)));
        }
        // On a Mac the old name may only be another spelling of the very file
        // the library is pointed at (#501).
        if ((!looked.notThere() || gone.answer == Answer::There)
            && !infrastructure::paths::opensByOtherAccentForm(old, newPath, stickRoot())) {
            return ChangeOutcome::failure(QStringLiteral("%1 is there again, so the library is not pointed away from "
                                                         "it. Run the check again.")
                                              .arg(QString::fromStdString(old)));
        }
    }

    // A row the scan listed and the write does not find fails the change,
    // and the save puts back whatever it had written. Carrying on would
    // point some catalogs at the file and leave the others at the old
    // path: the catalogs disagree, and the file, named by a row now, is no
    // longer unreferenced, so the next scan cannot offer it again.
    const auto vanished = [&](const QString &catalog, const std::string &spelling, size_t found, size_t listed) {
        return ChangeOutcome::failure(
            QStringLiteral("%1 no longer has every row the check found for %2 (%3 of %4), so no library is "
                           "pointed at %5: they would disagree. Run the check again.")
                .arg(catalog, QString::fromStdString(spelling))
                .arg(static_cast<qulonglong>(found))
                .arg(static_cast<qulonglong>(listed))
                .arg(QString::fromStdString(newPath)));
    };
    size_t pointed = 0;
    std::vector<std::string> carried;
    // Where the cue points were first, before any row is pointed.
    const std::string root = stickRoot();
    if (const std::string newKey = trackKeyOf(newPath, root); !newKey.empty()) {
        for (const std::string &oldKey : oldKeys()) {
            try {
                if (carryCueOrigins(ctx, root, oldKey, newKey, "/" + application::stickRelativePathOf(newPath, root),
                                    has("rekordbox") || has("onelibrary"), has("engine"))) {
                    carried.push_back("where its cue points were first carried to the new name");
                }
            } catch (const std::exception &e) {
                carried.push_back(std::string("where its cue points were first could not be carried and stays under "
                                              "the old name (")
                                  + e.what() + ")");
            }
        }
    }
    std::string engineWriteRoot;
    // The analysis, to the folder the new path gives (#551): its new files
    // written and flushed before any row names them, the rows pointed at
    // the file and at them in the same edit, the old files removed after
    // the commit, where no row names them. One that cannot go there stays,
    // and the relink goes on without it.
    std::string oldDat;
    std::string newDat;
    AnalysisSetDigests copied;  // of the bytes written as newDat's set
    std::vector<uint32_t> pdbPointedAtAnalysis;
    std::vector<std::int64_t> oneLibraryPointedAtAnalysis;
    try {
        const std::string path = newStickPath();
        std::optional<infrastructure::rekordbox::PdbRowWriter> pdb;
        FormatWriteSession *pdbSession = nullptr;
        if (spellings.contains("rekordbox")) {
            pdbSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, label);
            pdb.emplace(exportPdbOf(pdbSession->writeRoot()));
        }
        // This song's own export.pdb rows, by the paths the scan read.
        std::set<uint32_t> ownRows;
        if (const auto rows = spellings.find("rekordbox"); pdb && rows != spellings.end()) {
            for (const auto &[spelling, listed] : rows->second) {
                for (const std::string &onStick : rekordboxLookupSpellings(pioneer, spelling)) {
                    const auto ids = pdb->trackIdsWithFilePath(onStick);
                    ownRows.insert(ids.begin(), ids.end());
                    if (!ids.empty()) {
                        break;
                    }
                }
            }
        }
        // Where the song's rows point now: an earlier change of this save
        // may have moved its analysis already (#551 review, S10), in either
        // library (M7). Elsewhere only when none of them names the set
        // still (S13): a second row may name another one.
        std::string carry = (has("rekordbox") || has("onelibrary")) ? analysisToCarry(path) : std::string();
        if (!carry.empty()) {
            std::vector<std::string> namedNow;
            if (!ownRows.empty()) {
                if (const auto *index = sharedAnlzPathIndex(ctx, m_pioneerRoot)) {
                    for (const uint32_t id : ownRows) {
                        if (const auto now = index->pathFor(id); now && !now->empty()) {
                            namedNow.push_back(*now);
                        }
                    }
                }
            }
            if (const auto rows = spellings.find("onelibrary"); rows != spellings.end()) {
                for (const auto &[spelling, listed] : rows->second) {
                    for (const std::string &now : sharedOneLibraryWriter(ctx, pioneer).analysisFilesOfTrack(spelling)) {
                        if (!now.empty()) {
                            namedNow.push_back(now);
                        }
                    }
                }
            }
            const auto stillNamed = std::find_if(namedNow.begin(), namedNow.end(), [&](const std::string &now) {
                return application::normalizedPathKey(now) == application::normalizedPathKey(carry);
            });
            if (stillNamed == namedNow.end() && !namedNow.empty()) {
                carry = analysisInItsFolder(namedNow.front(), path) ? std::string() : namedNow.front();
            }
        }
        if (const std::string dat = carry; !dat.empty()) {
            const std::string folder = dat.substr(0, dat.find_last_of('/'));  // path-ok: a stick path, slashes
            // This song's rows that name it now, before anything is
            // written (#551 review, S3, S10): another song's row naming
            // the same set keeps it.
            std::set<uint32_t> namingDat;
            if (pdb) {
                for (const uint32_t id : pdb->trackIdsNamingAnalysisFile(dat)) {
                    if (ownRows.contains(id)) {
                        namingDat.insert(id);
                    }
                }
            }
            bool oneLibraryNames = false;
            if (const auto rows = spellings.find("onelibrary"); rows != spellings.end()) {
                for (const auto &[spelling, listed] : rows->second) {
                    oneLibraryNames = oneLibraryNames || !sharedOneLibraryWriter(ctx, pioneer).rowsOfTrackNamingAnalysis(spelling, dat).empty();
                }
            }
            // Each export.pdb row takes an analysis path of one length, its
            // own (#551 review, m1).
            std::string doesNotFit;
            const auto fits = [&](const std::string &target) {
                for (const uint32_t id : namingDat) {
                    const auto capacity = pdb->trackAnalyzePathCapacity(id);
                    if (capacity && *capacity == target.size()) {
                        continue;
                    }
                    doesNotFit = "export.pdb's entry takes an analysis path of "
                        + (capacity ? std::to_string(*capacity) + " characters" : std::string("no other length"));
                    return false;
                }
                return true;
            };
            const std::string former = "/" + application::stickRelativePathOf(oldPath, root);
            const AnalysisFolderPlace place =
                namingDat.empty() && !oneLibraryNames
                    ? AnalysisFolderPlace{}
                    : placeForAnalysis(root, path, dat, libraryRowsNaming(pioneer), libraryFilesListed(pioneer), former);
            std::string stays;
            if (namingDat.empty() && !oneLibraryNames) {
                ctx.log().record(label + ": no row of the song names " + dat + " any more, so no analysis is carried");
                stays = "no entry of the song names it any more";
            } else if (!place.targetDat.empty() && !fits(place.targetDat)) {
                stays = doesNotFit;
            } else if (writeAnalysisAtPlace(ctx, label, root, path, dat, place, AnalysisMoveChoice::LeaveConflict, &copied)) {
                oldDat = dat;
                newDat = place.targetDat;
            } else {
                stays = place.why;
            }
            if (!stays.empty()) {
                carried.push_back("its analysis stays in " + folder + " (" + stays + ")");
                // The DJ hears of it, not only the log (#551 review, S4).
                ctx.addSummaryNote(QStringLiteral("\"%1\" was relinked, but its analysis stays in %2: %3. A player looks "
                                                  "for it in the folder the new path gives, so it shows the song "
                                                  "without waveform and beat grid there.")
                                       .arg(QString::fromStdString(m_finding.title()), QString::fromStdString(folder),
                                            QString::fromStdString(stays)));
            }
        }
        if (const auto rows = spellings.find("rekordbox"); rows != spellings.end()) {
            FormatWriteSession &session = *pdbSession;
            infrastructure::rekordbox::PdbRowWriter &pdbRows = *pdb;
            std::set<uint32_t> namingOld;
            if (!oldDat.empty()) {
                for (const uint32_t id : pdbRows.trackIdsNamingAnalysisFile(oldDat)) {
                    namingOld.insert(id);
                }
            }
            const std::string stored = rekordboxPathOnStick(pioneer, newPath);
            if (stored.empty()) {
                // relinkRefusalFor() said so at scan time; checked again
                // before export.pdb is written (#187).
                return ChangeOutcome::failure(
                    QStringLiteral("%1 is not on the stick, so export.pdb is not pointed at it.")
                        .arg(QString::fromStdString(newPath)));
            }
            const std::string name = basenameOf(newPath);
            for (const auto &[spelling, listed] : rows->second) {
                // By the path, not the id from the scan: a re-export renumbers.
                // The row's own spelling first, then the disk's (see
                // rekordboxLookupSpellings).
                std::vector<uint32_t> ids;
                for (const std::string &onStick : rekordboxLookupSpellings(pioneer, spelling)) {
                    ids = pdbRows.trackIdsWithFilePath(onStick);
                    if (!ids.empty()) {
                        break;
                    }
                }
                if (ids.size() < listed) {
                    return vanished(QStringLiteral("export.pdb"), spelling, ids.size(), listed);
                }
                for (const uint32_t id : ids) {
                    std::string refusal;
                    if (!pdbRows.setTrackFilePath(id, name, stored, &refusal)) {
                        if (refusal.empty()) {
                            return vanished(QStringLiteral("export.pdb"), spelling, 0, listed);
                        }
                        return ChangeOutcome::failure(
                            QStringLiteral("export.pdb cannot be pointed at %1: %2. Moving the file back instead "
                                           "works for every catalog.")
                                .arg(QString::fromStdString(newPath), QString::fromStdString(refusal)));
                    }
                    if (namingOld.contains(id) && !pdbRows.setTrackAnalyzePath(id, newDat, &refusal)) {
                        return ChangeOutcome::failure(
                            QStringLiteral("export.pdb cannot be pointed at the analysis of %1 in %2: %3.")
                                .arg(QString::fromStdString(newPath), QString::fromStdString(newDat),
                                     QString::fromStdString(refusal)));
                    }
                    if (namingOld.contains(id)) {
                        pdbPointedAtAnalysis.push_back(id);
                    }
                    ++pointed;
                }
            }
            if (!pdbRows.commit()) {
                return ChangeOutcome::failure(QString::fromStdString(pdbRows.notWrittenText()));
            }
            session.noteItemApplied();
        }
        if (const auto rows = spellings.find("onelibrary"); rows != spellings.end()) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            for (const auto &[spelling, listed] : rows->second) {
                size_t found = 0;
                try {
                    found = static_cast<size_t>(writer.setTrackPath(spelling, newPath));
                } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    found = 0;
                }
                if (found < listed) {
                    return vanished(QStringLiteral("OneLibrary"), spelling, found, listed);
                }
                if (!oldDat.empty()) {
                    // A row naming another set keeps it.
                    writer.setAnalysisPathOfTrack(newPath, oldDat, newDat, &oneLibraryPointedAtAnalysis);
                }
                pointed += found;
            }
        }
        if (const auto rows = spellings.find("engine"); rows != spellings.end()) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 1, label);
            for (const auto &[spelling, listed] : rows->second) {
                const auto found = static_cast<size_t>(std::max(
                    0, infrastructure::engine::setEngineTrackPath(session.writeRoot(), session.realRoot(), spelling,
                                                                  newPath)));
                if (found < listed) {
                    return vanished(productName(domain::product_names::kEngineDj), spelling, found, listed);
                }
                pointed += found;
            }
            session.noteItemApplied();
            engineWriteRoot = session.writeRoot();
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (pointed == 0) {
        return ChangeOutcome::skip();
    }
    if (!oldDat.empty()) {
        // Changes after this one in the save find the analysis where the
        // rows name it now (#551 review, M1).
        analysisPathsRepointed(ctx, m_pioneerRoot, pdbPointedAtAnalysis, oneLibraryPointedAtAnalysis, newDat);
        queueOldAnalysisRemoval(ctx, label, root, oldDat, id(), copied);
        carried.push_back("its analysis moved to " + newDat.substr(0, newDat.find_last_of('/')));  // path-ok: a stick path
    }
    // What Seabass keeps of the track by its path goes with it, as far as
    // it can: never at the cost of the relink.
    carryTrackRecords(ctx, spellings.count("rekordbox") > 0 || spellings.count("onelibrary") > 0,
                      spellings.count("engine") > 0, engineWriteRoot, carried);
    std::string carriedWords;
    for (const std::string &one : carried) {
        carriedWords += "; " + one;
    }
    ctx.log().record(label + ": pointed " + std::to_string(pointed) + " row(s) for \"" + m_finding.title() + "\" at "
                     + newPath + " (was " + oldPath + ")" + carriedWords);
    return ChangeOutcome::success();
}

// ---- An accent stored another way (#501) --------------------------------

namespace
{

constexpr const char *RespellLabel = "accents";

// The player's kept analysis is recognised by its row's Track.path as well as
// by the key, which stays: it is given the new spelling, or the original
// could not be restored any more. Never at the cost of the row.
enum class KeptAnalysis { Fine, LeftBehind, Damaged };
KeptAnalysis respellKeptEngineAnalysis(SaveContext &ctx, const std::string &engine, const std::string &root, const std::string &file)
{
    const std::string key = trackKeyOf(file, root);
    try {
        auto &store = saveKeptEngineStore(ctx, root);
        const auto found = store.find(key);
        if (found.status == application::KeptEngineAnalysisLookup::Status::None) {
            return KeptAnalysis::Fine;
        }
        if (found.status == application::KeptEngineAnalysisLookup::Status::Damaged) {
            ctx.log().record(std::string(RespellLabel) + ": the player's kept analysis of " + file
                             + " could not be read: " + found.error);
            // Unread now or of a newer Seabass, it may be whole.
            return found.unread || found.foreign ? KeptAnalysis::LeftBehind : KeptAnalysis::Damaged;
        }
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 0, RespellLabel);
        for (const auto &[id, path] : infrastructure::engine::engineTrackPaths(session.writeRoot())) {
            if (id == found.entry.trackId && path != found.entry.trackFile
                && application::normalizedPathKey(path) == application::normalizedPathKey(found.entry.trackFile)) {
                application::KeptEngineAnalysis entry = found.entry;
                entry.trackFile = path;
                store.keep(entry);
            }
        }
    } catch (const std::exception &e) {
        ctx.log().record(std::string(RespellLabel) + ": the player's kept analysis of " + file
                         + " keeps the old spelling: " + e.what());
        return KeptAnalysis::LeftBehind;
    }
    return KeptAnalysis::Fine;
}

// A name put right in OneLibrary, for the original of rekordbox's analysis
// kept of it.
struct Respelled
{
    QString name;
    std::string from;  // the paths from the stick's root
    std::string to;
    std::uint64_t fileBytes = 0;
};

// Every spelling the stick's libraries have now of the tracks with a key of
// `keys`, by key. Throws where a library can't be read whole.
std::map<std::string, std::set<std::string>> spellingsNow(SaveContext &ctx, const std::string &pioneer,
                                                          const std::string &engine, const std::string &root,
                                                          const std::set<std::string> &keys)
{
    std::map<std::string, std::set<std::string>> spellings;
    const auto read = [&](const std::string &format, const std::string &catalog) {
        for (const auto &[id, file] : filesNamedNow(ctx, format, catalog)) {
            if (const std::string key = trackKeyOf(file, root); keys.contains(key)) {
                spellings[key].insert(infrastructure::paths::spellingBelowStickRoot(root, file).value_or(std::string()));
            }
        }
    };
    if (mayBeThere(exportPdbOf(pioneer))) {
        const auto *index = sharedAnlzPathIndex(ctx, QString::fromStdString(pioneer));
        if (index == nullptr || index->sawForeignPage()) {
            throw std::runtime_error("export.pdb does not read whole");
        }
        read("rekordbox", pioneer);
    }
    read("onelibrary", pioneer);
    if (!engine.empty() && mayBeThere(engineDbOf(engine))) {
        read("engine", engine);
    }
    return spellings;
}

// What the songs put right have of rekordbox's kept originals after it.
struct OriginalsAfterRespelling
{
    // Whose note could not be read or written, or not be told.
    QStringList leftBehind;
    // Whose rows name two analyses now, of which one was never kept:
    // OneLibrary's moved with the name, export.pdb names the kept one still.
    // Restore refuses these until Undo Last Save.
    QStringList blocked;
};

// rekordbox's kept original notes whose it is by the spelling of the file's
// name, and keptFollowsItsTrack() goes by that (#617): the note gets the new
// one. Two tracks of almost one name share one kept original (#479), so only
// where it was kept of a file spelled as this one's rows were, of its size,
// and no library has a row of another spelling. export.pdb's may keep the old
// one, and then the note does too. Never at the cost of the rows.
OriginalsAfterRespelling respellKeptRekordboxAnalyses(SaveContext &ctx, const std::string &pioneer,
                                                      const std::string &engine, const std::string &root,
                                                      const std::vector<Respelled> &respelled)
{
    OriginalsAfterRespelling after;
    std::optional<std::map<std::string, std::set<std::string>>> spellings;
    const auto namesTwoAnalyses = [&](const std::string &stickPath, const infrastructure::local::KeptRekordboxAnalysis &kept) {
        const auto *index = mayBeThere(exportPdbOf(pioneer)) ? sharedAnlzPathIndex(ctx, QString::fromStdString(pioneer)) : nullptr;
        if (index == nullptr
            || std::none_of(kept.files.begin(), kept.files.end(), [&](const auto &set) { return index->names(set.datPath); })) {
            return false;
        }
        const std::string file = pathToUtf8(pathFromUtf8(root) / pathFromUtf8(stickPath.substr(1)));
        const std::vector<std::string> named = sharedOneLibraryWriter(ctx, pioneer).analysisFilesOfTrack(file);
        return std::any_of(named.begin(), named.end(), [&](const std::string &dat) {
            return std::none_of(kept.files.begin(), kept.files.end(), [&](const auto &set) {
                return application::normalizedPathKey(set.datPath) == application::normalizedPathKey(dat);
            });
        });
    };
    for (const Respelled &one : respelled) {
        const auto say = [&](const std::string &what) {
            ctx.log().record(std::string(RespellLabel) + ": rekordbox's kept analysis of " + one.to + " " + what);
        };
        try {
            const std::string key = application::normalizedPathKey(one.to.substr(1));
            auto &store = saveKeptRekordboxStore(ctx, root);
            auto found = store.find(key);
            using Status = infrastructure::local::KeptRekordboxAnalysisLookup::Status;
            if (found.status == Status::None || (found.status == Status::Found && found.entry.stickPath == one.to)) {
                continue;
            }
            if (found.status == Status::Damaged) {
                throw std::runtime_error(found.error);
            }
            if (found.entry.stickPath != one.from || found.entry.audioFileSize != one.fileBytes) {
                say("is of another file, " + found.entry.stickPath + ", and stays as it is");
                continue;
            }
            if (!spellings) {
                std::set<std::string> keys;
                for (const Respelled &each : respelled) {
                    keys.insert(application::normalizedPathKey(each.to.substr(1)));
                }
                spellings = spellingsNow(ctx, pioneer, engine, root, keys);
            }
            if ((*spellings)[key] != std::set<std::string>{one.to}) {
                const bool blocked = namesTwoAnalyses(one.to, found.entry);
                say(std::string("keeps the old spelling: a library has another one than the new")
                    + (blocked ? ", and names the old analysis, so it can't be restored as things are now" : ""));
                if (blocked) {
                    after.blocked << one.name;
                }
                continue;
            }
            const auto record = store.findRecord(key);
            if (record.status != infrastructure::local::KeptRekordboxRecordLookup::Status::Found) {
                throw std::runtime_error("its record is missing or cannot be read " + record.error);
            }
            found.entry.stickPath = one.to;
            store.keep(found.entry, record.record);
            say("is noted for the new spelling");
        } catch (const std::exception &e) {
            say(std::string("keeps the old spelling: ") + e.what());
            after.leftBehind << one.name;
        }
    }
    return after;
}

// `titles`, quoted, the first few of them.
QString someOf(const QStringList &titles)
{
    constexpr int Named = 5;
    QString said;
    for (int i = 0; i < titles.size() && i < Named; ++i) {
        said += (i > 0 ? QStringLiteral(", \"") : QStringLiteral("\"")) + titles[i] + QStringLiteral("\"");
    }
    return titles.size() > Named ? said + QStringLiteral(" and %1 more").arg(titles.size() - Named) : said;
}

}  // namespace

RespellAccentsChange::RespellAccentsChange(QString pioneerRoot, QString enginePath, std::vector<Item> items)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_items(std::move(items))
{
}

QString RespellAccentsChange::description() const
{
    return m_items.size() == 1 ? QStringLiteral("Put an accent in the library's name for \"%1\" right").arg(nameOf(m_items.front().finding))
                               : QStringLiteral("Put accents in the library's names for %1 tracks right").arg(m_items.size());
}

QStringList RespellAccentsChange::formatsTouched() const
{
    QStringList formats;
    for (const Item &item : m_items) {
        for (const QString &format : formatsOf(item.finding)) {
            if (!formats.contains(format)) {
                formats << format;
            }
        }
    }
    return formats;
}

std::vector<BackupTarget> RespellAccentsChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    std::set<std::string> named;
    for (const Item &item : m_items) {
        for (BackupTarget &target :
             RelinkMovedFileChange(m_pioneerRoot, m_enginePath, item.finding, {}).filesToBackup(ctx)) {
            if (named.insert(target.file).second) {
                targets.push_back(std::move(target));
            }
        }
    }
    return targets;
}

ChangeOutcome RespellAccentsChange::apply(SaveContext &ctx)
{
    m_skipped = 0;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    const std::string root =
        infrastructure::paths::normalStickRootForCatalogPath(m_pioneerRoot.isEmpty() ? engine : pioneer);

    // The libraries as this save has left them so far.
    std::map<std::string, std::set<std::string>> formatsByKey;
    std::set<std::string> formats;
    for (const Item &item : m_items) {
        for (const domain::Track &row : item.finding.rows) {
            formatsByKey[application::normalizedPathKey(row.filePath)].insert(row.format);
            formats.insert(row.format);
        }
    }
    application::CatalogTracks catalogs;
    try {
        if (formats.contains("onelibrary")) {
            // Live once this save has written to it, else from a read copy.
            const auto purpose = existingOneLibraryWriter(ctx, pioneer) ? infrastructure::ReadFor::Writing
                                                                        : infrastructure::ReadFor::Reading;
            catalogs.oneLibrary = infrastructure::onelibrary::OneLibraryReader(pioneer, purpose).readTracks();
        }
        if (formats.contains("engine")) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, static_cast<int>(m_items.size()), RespellLabel);
            infrastructure::engine::LibdjinteropEngineReader reader(session.writeRoot());
            reader.setAudioRoot(session.realRoot());
            catalogs.engine = reader.readTracks();
        }
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QStringLiteral("The library could not be read, so no name was put right (%1). Check the "
                                                     "library again, then try once more.")
                                          .arg(userFacingReadError(QString::fromUtf8(e.what()))));
    }
    std::vector<domain::Track> rows;
    for (const auto *catalog : {&catalogs.oneLibrary, &catalogs.engine}) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            const auto asked = formatsByKey.find(application::normalizedPathKey(row.filePath));
            if (asked != formatsByKey.end() && asked->second.contains(row.format)) {
                rows.push_back(row);
            }
        }
    }
    std::map<std::string, application::AccentRespelling> now;
    // The file's tags as the check read them: path and size are compared below.
    const auto tagsAtTheCheck = [&](const std::string &file) -> std::optional<application::FileMetadata> {
        for (const Item &item : m_items) {
            if (const auto *offered = item.finding.only(); offered != nullptr && offered->file.filePath == file) {
                application::FileMetadata tags;
                tags.title = offered->file.title;
                tags.artist = offered->file.artist;
                return tags;
            }
        }
        return std::nullopt;
    };
    for (auto &one : application::findAccentRespellings(rows, catalogs, root, tagsAtTheCheck)) {
        const std::string key = application::normalizedPathKey(one.finding.expectedPath);
        now.emplace(key, std::move(one));
    }

    int done = 0;
    int looked = 0;
    int notReached = 0;
    QStringList keptLeftBehind;
    QStringList keptDamaged;
    std::vector<Respelled> respelled;
    QString firstLeft;
    const auto leave = [&](const Item &item, const std::string &why) {
        if (m_skipped++ == 0) {
            firstLeft = QStringLiteral("\"%1\": %2").arg(nameOf(item.finding), QString::fromStdString(why));
        }
        ctx.log().record(std::string(RespellLabel) + ": left alone, " + why + " -> " + item.finding.expectedPath);
    };
    for (const Item &item : m_items) {
        // Between tracks: what is written by then stays, and Undo knows it.
        if (ctx.cancel().cancelled()) {
            notReached = static_cast<int>(m_items.size()) - looked;
            break;
        }
        ctx.status(QStringLiteral("Putting names right: %1 of %2").arg(++looked).arg(m_items.size()));
        const auto found = now.find(application::normalizedPathKey(item.finding.expectedPath));
        if (found == now.end()) {
            leave(item, "the library or the stick has it otherwise now");
            continue;
        }
        const application::AccentRespelling &one = found->second;
        const auto *offered = item.finding.only();
        const auto *file = one.finding.only();
        if (!one.offered() || file == nullptr) {
            leave(item, one.whyNot);
            continue;
        }
        if (offered == nullptr || offered->file.filePath != file->file.filePath
            || offered->file.fileSizeBytes != file->file.fileSizeBytes) {
            leave(item, "the file has changed since the check");
            continue;
        }
        if (!one.finding.oneClick() && !item.confirmed) {
            leave(item, file->reason);
            continue;
        }
        const ChangeOutcome outcome =
            RelinkMovedFileChange(m_pioneerRoot, m_enginePath, one.finding, file->file).apply(ctx);
        if (!outcome.ok) {
            return outcome;
        }
        if (outcome.skipped) {
            leave(item, "the file is no longer there");
            continue;
        }
        ++done;
        const auto inOneLibrary = std::find_if(one.finding.rows.begin(), one.finding.rows.end(),
                                               [](const domain::Track &row) { return row.format == "onelibrary"; });
        if (inOneLibrary != one.finding.rows.end()) {
            const auto from = infrastructure::paths::spellingBelowStickRoot(root, inOneLibrary->filePath);
            const auto to = infrastructure::paths::spellingBelowStickRoot(root, file->file.filePath);
            if (from && to && to->size() > 1) {
                respelled.push_back({nameOf(item.finding), *from, *to, file->file.fileSizeBytes});
            }
        }
        if (std::any_of(one.finding.rows.begin(), one.finding.rows.end(),
                        [](const domain::Track &row) { return row.format == "engine"; })) {
            switch (respellKeptEngineAnalysis(ctx, engine, root, file->file.filePath)) {
            case KeptAnalysis::Fine:
                break;
            case KeptAnalysis::LeftBehind:
                keptLeftBehind << nameOf(item.finding);
                break;
            case KeptAnalysis::Damaged:
                keptDamaged << nameOf(item.finding);
                break;
            }
        }
    }
    if (notReached > 0 && done == 0) {
        return ChangeOutcome::cancel();
    }
    const OriginalsAfterRespelling originals = respellKeptRekordboxAnalyses(ctx, pioneer, engine, root, respelled);
    if (m_skipped > 0) {
        const QString left = m_skipped == 1
            ? QStringLiteral("1 track with an accented letter written another way was left alone. ")
            : QString::number(m_skipped) + QStringLiteral(" tracks with an accented letter written another way were left alone. The first: ");
        ctx.addSummaryNote(left + firstLeft + QStringLiteral(". Check the library again to see what it holds."));
    }
    if (notReached > 0) {
        m_skipped += notReached;
        ctx.addSummaryNote(QStringLiteral("Stopped at your request: %1 put right, %2 not. Check the library again to go on.")
                               .arg(done == 1 ? QStringLiteral("1 name was") : QStringLiteral("%1 names were").arg(done))
                               .arg(notReached));
    }
    if (!keptLeftBehind.isEmpty()) {
        ctx.addSummaryNote(QStringLiteral("The player's original analysis, kept for %1, could not be given the new name, so it "
                                          "can't be put back as things are now. Undo Last Save brings both back.")
                               .arg(someOf(keptLeftBehind)));
    }
    if (!keptDamaged.isEmpty()) {
        ctx.addSummaryNote(QStringLiteral("The player's original analysis, kept for %1, is damaged and can't be put back. It was "
                                          "so before this save.")
                               .arg(someOf(keptDamaged)));
    }
    if (!originals.blocked.isEmpty()) {
        const bool several = originals.blocked.size() > 1;
        ctx.addSummaryNote(
            QStringLiteral("rekordbox's original analysis, kept for %1, can't be restored as things are now, because "
                           "DeviceLibrary keeps the old %2 and the old analysis files. %3 Undo Last Save brings the way back.")
                .arg(several ? QStringLiteral("%1 songs (%2)").arg(QString::number(originals.blocked.size()), someOf(originals.blocked))
                             : someOf(originals.blocked),
                     several ? QStringLiteral("names") : QStringLiteral("name"),
                     several ? QStringLiteral("The originals stay kept.") : QStringLiteral("The original stays kept.")));
    }
    if (!originals.leftBehind.isEmpty()) {
        ctx.addSummaryNote(QStringLiteral("rekordbox's original analysis, kept for %1, could not be given the new name, because "
                                          "it or a library could not be read or written. Restore original analysis may leave "
                                          "such a track alone. Undo Last Save brings the old name back.")
                               .arg(someOf(originals.leftBehind)));
    }
    return done == 0 ? ChangeOutcome::leaveAlone() : ChangeOutcome::success();
}

}  // namespace seabass::gui
