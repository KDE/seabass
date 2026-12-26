// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <map>
#include <string>

namespace seabass::gui
{

// application::normalizedPathKey() of the path, "." and ".." resolved.
std::string trackPathKey(const std::string &path);

// What a staged edit of one track is known by, after its kind: the path's
// key, "|", and the path as it is spelled, "/" between its parts. By the key
// alone the edit of one of two files of almost the same name took the place
// of the other's (#479).
std::string editedFileKey(const std::string &path);
// Whether two paths name one file: spelled alike, or of one trackPathKey()
// and a row of the one is the other's (paths::isRowOfFile()), the file there
// or not. Where the stick cannot tell they are two.
bool sameTrackFile(const std::string &a, const std::string &b);
// An edit of `path`'s file staged under another spelling of it: the first of
// `ids` that is `id` (made with editedFileKey(path)) but for the spelling,
// and whose path `isIt` takes for the file. Empty when there is none.
QString stagedUnderAnotherSpelling(const QStringList &ids, const QString &id, const std::string &path,
                                   const std::function<bool(const std::string &other)> &isIt);

// The change of an analysis with `id` (made with editedFileKey(stickPath))
// waiting among `ids`: itself, or one of the same file under another
// spelling. Empty when there is none. `stickRoot`: where stick paths start.
QString analysisStagedAs(const QStringList &ids, const QString &id, const std::string &stickPath, const std::string &stickRoot);

// The entry of `staged`, by change id, for `path`'s file: `id`'s own, else
// that of another spelling of the file.
template <typename Value>
typename std::map<QString, Value>::const_iterator editOf(const std::map<QString, Value> &staged, const QString &id,
                                                         const std::string &path)
{
    if (const auto own = staged.find(id); own != staged.end()) {
        return own;
    }
    const QString stem = id.chopped(QString::fromStdString(editedFileKey(path)).size())
        + QString::fromStdString(trackPathKey(path)) + QLatin1Char('|');
    for (auto at = staged.lower_bound(stem); at != staged.end() && at->first.startsWith(stem); ++at) {
        if (sameTrackFile(path, at->first.mid(stem.size()).toStdString())) {
            return at;
        }
    }
    return staged.end();
}

}  // namespace seabass::gui
