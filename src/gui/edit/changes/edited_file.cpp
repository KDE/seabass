// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/edited_file.hpp"

#include <optional>

#include "application/path_key.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

namespace seabass::gui
{

std::string trackPathKey(const std::string &path)
{
    return application::normalizedPathKey(pathToUtf8(pathFromUtf8(path).lexically_normal()));
}

std::string editedFileKey(const std::string &path)
{
    return trackPathKey(path) + "|" + pathToGenericUtf8(pathFromUtf8(path).lexically_normal());
}

bool sameTrackFile(const std::string &a, const std::string &b)
{
    if (a.empty() || b.empty()) {
        return a == b;
    }
    if (infrastructure::paths::spelledAlike(a, b)) {
        return true;
    }
    if (trackPathKey(a) != trackPathKey(b)) {
        return false;
    }
    // As a save finds the file's rows, so also of a file that is not there:
    // two edits of it would both be written, the earlier one last (#479).
    infrastructure::paths::FolderNames folders;
    return infrastructure::paths::isRowOfFile(a, b, folders) == std::optional<bool>(true);
}

QString stagedUnderAnotherSpelling(const QStringList &ids, const QString &id, const std::string &path,
                                   const std::function<bool(const std::string &other)> &isIt)
{
    const QString stem = id.chopped(QString::fromStdString(editedFileKey(path)).size())
        + QString::fromStdString(trackPathKey(path)) + QLatin1Char('|');
    for (const QString &other : ids) {
        if (other != id && other.startsWith(stem) && isIt(other.mid(stem.size()).toStdString())) {
            return other;
        }
    }
    return {};
}

QString analysisStagedAs(const QStringList &ids, const QString &id, const std::string &stickPath, const std::string &stickRoot)
{
    if (ids.contains(id)) {
        return id;
    }
    const auto onStick = [&](const std::string &path) { return infrastructure::rekordbox::trackFilePathOnStick(stickRoot, path); };
    return stagedUnderAnotherSpelling(ids, id, stickPath,
                                      [&](const std::string &other) { return sameTrackFile(onStick(stickPath), onStick(other)); });
}

}  // namespace seabass::gui
