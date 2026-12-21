// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/remove_unused_files_change.hpp"

#include <algorithm>
#include <filesystem>
#include <set>
#include <system_error>

#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/cleanup/unused_files_scan.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *BackupLabel = "unused-file";

bool gone(const std::filesystem::path &file)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(infrastructure::longPathSafe(file), ec);
    std::error_code linkEc;
    return !std::filesystem::exists(status) && !infrastructure::isLink(file, linkEc);
}

}  // namespace

RemoveUnusedFilesChange::RemoveUnusedFilesChange(QString stickRoot, std::vector<std::string> relativePaths,
                                                 FailedCatalogs failedCatalogs)
    : m_stickRoot(std::move(stickRoot)), m_planned(std::move(relativePaths)), m_failedCatalogs(std::move(failedCatalogs))
{
}

QString RemoveUnusedFilesChange::id() const
{
    return changeId();
}

QString RemoveUnusedFilesChange::owner() const
{
    return QStringLiteral("clean-up");
}

QString RemoveUnusedFilesChange::description() const
{
    return QStringLiteral("Remove %1 files no library on the stick uses").arg(m_planned.size());
}

QString RemoveUnusedFilesChange::subject() const
{
    return QStringLiteral("%1 files no library uses").arg(m_planned.size());
}

QString RemoveUnusedFilesChange::unit() const
{
    return QStringLiteral("files");
}

QString RemoveUnusedFilesChange::verb() const
{
    return QStringLiteral("removed");
}

QStringList RemoveUnusedFilesChange::targetPaths() const
{
    QStringList paths;
    const std::filesystem::path root = pathFromQString(m_stickRoot);
    for (const std::string &relative : m_planned) {
        paths << pathToQString(root / pathFromUtf8(relative));
    }
    return paths;
}

RemoveUnusedFilesChange::Verified RemoveUnusedFilesChange::verified(SaveContext &ctx) const
{
    Verified verified;
    try {
        std::vector<std::string> failed;
        if (m_failedCatalogs) {
            failed = m_failedCatalogs();
        }
        // The save holds the stick's lock, so nothing of ours is mid-save: no grace for a temporary file.
        const auto scan = infrastructure::cleanup::scanUnusedFiles(m_stickRoot.toStdString(), failed, ctx.cancel(), 0);
        if (!scan.usable) {
            verified.refusal = scan.refusal;
        } else {
            const std::set<std::string> planned(m_planned.begin(), m_planned.end());
            for (const infrastructure::cleanup::UnusedFile &file : scan.files) {
                if (planned.count(file.relativePath) != 0) {
                    verified.relativePaths.push_back(file.relativePath);
                }
            }
        }
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &e) {
        verified.refusal = std::string("looking at the stick failed: ") + e.what();
    }
    return verified;
}

// Only a file that is unused right now goes into the record: one the change
// will leave is never written back by a rollback.
std::vector<BackupTarget> RemoveUnusedFilesChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    const std::filesystem::path root = pathFromQString(m_stickRoot);
    const Verified verifiedNow = verified(ctx);
    for (const std::string &relative : verifiedNow.relativePaths) {
        targets.push_back({pathToUtf8(root / pathFromUtf8(relative)), BackupLabel});
    }
    return targets;
}

ChangeOutcome RemoveUnusedFilesChange::apply(SaveContext &ctx)
{
    m_removed = 0;
    const Verified now = verified(ctx);
    if (!now.refusal.empty()) {
        ctx.log().record("unused files: left everything as it is. " + now.refusal);
        ctx.addSummaryNote(QStringLiteral("The unused files were not removed, and stay staged. %1")
                               .arg(QString::fromStdString(now.refusal)));
        return ChangeOutcome::leaveAlone();
    }
    const std::filesystem::path root = pathFromQString(m_stickRoot);
    const std::set<std::string> kept = [&] {
        std::set<std::string> all(m_planned.begin(), m_planned.end());
        for (const std::string &relative : now.relativePaths) {
            all.erase(relative);
        }
        return all;
    }();
    for (const std::string &relative : kept) {
        ctx.log().record("unused files: kept \"" + relative + "\", a library names it now or it is not there");
    }
    if (now.relativePaths.empty()) {
        return ChangeOutcome::skip();
    }
    int removed = 0;
    for (const std::string &relative : now.relativePaths) {
        ctx.cancel().throwIfCancelled();
        const std::filesystem::path file = root / pathFromUtf8(relative);
        const std::string where = pathToUtf8(file);
        if (gone(file)) {
            continue;
        }
        // Backed up before the first change ran (filesToBackup()); asked again for a save that applies
        // changes without that pass.
        ctx.backupOnce(where, BackupLabel);
        std::string failure;
        if (!infrastructure::removeEntry(file, failure)) {
            return ChangeOutcome::failure(
                QStringLiteral("Seabass could not remove \"%1\": %2. The files already removed are put back. Check "
                               "that the stick is connected and not write protected, then save again.")
                    .arg(pathToQString(file.filename()), QString::fromStdString(failure)));
        }
        ++removed;
    }
    m_removed = removed;
    ctx.log().record("unused files: removed " + std::to_string(removed) + " files, kept " + std::to_string(kept.size()));
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
