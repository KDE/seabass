// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/delete_orphan_change.hpp"

#include <memory>
#include <string>

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"

namespace seabass::gui
{

DeleteOrphanChange::DeleteOrphanChange(QString path, domain::LibraryConsistencyIssue issue)
    : m_path(std::move(path)), m_issue(std::move(issue))
{
}

QString DeleteOrphanChange::id() const
{
    return "orphan:" + issueKeyFor(m_issue);
}

QString DeleteOrphanChange::owner() const
{
    return QStringLiteral("library-health");
}

QString DeleteOrphanChange::description() const
{
    QString title =
        m_issue.brokenGroup.empty() ? QString("?") : QString::fromStdString(m_issue.brokenGroup.front().title);
    return QStringLiteral("Delete %1 orphaned OneLibrary row(s) (\"%2\")").arg(m_issue.brokenGroup.size()).arg(title);
}

QString DeleteOrphanChange::verb() const
{
    return QStringLiteral("removed");
}

QString DeleteOrphanChange::unit() const
{
    // "entries", not "rows": a row is what the catalog calls it, an
    // entry is what a person sees in a list. The summary is read by
    // someone who just deleted something and wants to know what.
    return QStringLiteral("entries");
}

QStringList DeleteOrphanChange::formatsTouched() const
{
    return {"onelibrary"};
}

// OneLibrary only, one database, path derived from the root alone.
std::vector<BackupTarget> DeleteOrphanChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    // The row id is irrelevant for OneLibrary -- one shared database
    // whatever the track -- but the format is what selects that branch.
    for (const auto &file : filesWrittenFor(WriteScope{.cueData = false}, {"onelibrary", std::string()}, m_path, ctx)) {
        targets.push_back({file, "consistency-delete-orphan"});
    }
    return targets;
}

ChangeOutcome DeleteOrphanChange::apply(SaveContext &ctx)
{
    m_fileBack = !stillMissing(ctx, m_issue, m_path);
    if (m_fileBack) {
        return ChangeOutcome::leaveAlone();
    }
    std::string root = m_path.toStdString();
    // The save's one writer for this database, not a private one under its
    // own key: a private writer never saw finishWriting(), so its rows were
    // folded only by SQLite at ~SaveContext -- after the summary had already
    // said "Done", with no measurement and no warning if that fold failed.
    ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(root), "consistency-delete-orphan");
    auto &writer = sharedOneLibraryWriter(ctx, root);
    using Row = infrastructure::onelibrary::OneLibraryCueWriter::ScannedRow;
    bool removedAny = false;
    for (const auto &broken : m_issue.brokenGroup) {
        // By id, and only while the row still names what the scan saw: by
        // path, a second pass over one file fell back to another spelling
        // and took a different file's row (#417).
        const std::int64_t contentId = std::stoll(broken.sourceId);
        const bool removed = writer.scannedRow(contentId, broken.filePath) == Row::AsScanned;
        if (removed) {
            writer.removeTracksByContentIds({contentId});
            removedAny = true;
        }
        ctx.log().record(std::string(removed ? "consistency: deleted orphaned OneLibrary row \""
                                             : "consistency: orphaned OneLibrary row gone or changed since the scan \"")
                         + broken.title + "\"");
    }
    return removedAny ? ChangeOutcome::success() : ChangeOutcome::skip();
}

}  // namespace seabass::gui
