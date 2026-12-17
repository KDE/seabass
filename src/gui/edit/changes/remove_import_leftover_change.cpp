// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/remove_import_leftover_change.hpp"

#include <filesystem>
#include <system_error>

#include "application/path_key.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *BackupLabel = "consistency-import-leftover";

bool gone(const std::filesystem::path &file)
{
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(infrastructure::longPathSafe(file), ec);
    std::error_code linkEc;
    return !std::filesystem::exists(status) && !infrastructure::isLink(file, linkEc);
}

}  // namespace

QString removeImportLeftoverChangeId(const std::string &path)
{
    return "import-leftover:" + QString::fromStdString(application::normalizedPathKey(path));
}

RemoveImportLeftoverChange::RemoveImportLeftoverChange(QString stickRoot, QString path)
    : m_stickRoot(std::move(stickRoot)), m_path(std::move(path))
{
}

QString RemoveImportLeftoverChange::id() const
{
    return removeImportLeftoverChangeId(m_path.toStdString());
}

QString RemoveImportLeftoverChange::owner() const
{
    return QStringLiteral("library-health");
}

QString RemoveImportLeftoverChange::description() const
{
    return QStringLiteral("Remove \"%1\", left by an interrupted import").arg(subject());
}

QString RemoveImportLeftoverChange::subject() const
{
    return pathToQString(pathFromQString(m_path).filename());
}

QString RemoveImportLeftoverChange::unit() const
{
    return QStringLiteral("files");
}

QString RemoveImportLeftoverChange::verb() const
{
    return QStringLiteral("removed");
}

// Only a file that is provably Seabass's right now goes into the record:
// one the change will leave is never written back by a rollback.
std::vector<BackupTarget> RemoveImportLeftoverChange::filesToBackup(SaveContext &ctx) const
{
    (void)ctx;
    const std::filesystem::path file = pathFromQString(m_path);
    if (!infrastructure::track_import::importLeftoverRefusal(pathFromQString(m_stickRoot), file).empty()) {
        return {};
    }
    return {{pathToUtf8(file), BackupLabel}};
}

ChangeOutcome RemoveImportLeftoverChange::apply(SaveContext &ctx)
{
    const std::filesystem::path file = pathFromQString(m_path);
    const std::string where = pathToUtf8(file);
    if (gone(file)) {
        ctx.log().record("import leftover: \"" + where + "\" was gone already");
        return ChangeOutcome::skip();
    }
    const std::string refusal =
        infrastructure::track_import::importLeftoverRefusal(pathFromQString(m_stickRoot), file);
    if (!refusal.empty()) {
        ctx.log().record("import leftover: left \"" + where + "\" as it is. " + refusal);
        return ChangeOutcome::leaveAlone();
    }
    // Backed up before the first change ran (filesToBackup()); asked again
    // for a save that applies changes without that pass.
    ctx.backupOnce(where, BackupLabel);
    // removeEntry(), not std::filesystem::remove(): an exFAT driver on
    // macOS hands back a non-ASCII name decomposed and unlinks only the
    // composed spelling, and a remove that finds nothing is "gone", which
    // removeEntry() answers true.
    std::string failure;
    if (!infrastructure::removeEntry(file, failure)) {
        return ChangeOutcome::failure(
            QStringLiteral("Seabass could not remove \"%1\": %2. The file is still on the stick, as it was. Check "
                           "that the stick is connected and not write protected, then save again.")
                .arg(subject(), QString::fromStdString(failure)));
    }
    ctx.log().record("import leftover: removed \"" + where + "\"");
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
