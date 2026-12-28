// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/staged_edits_store.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include "application/library_file_name.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::gui
{

namespace
{

QString fromPath(const std::filesystem::path &path)
{
    return QString::fromStdString(seabass::pathToGenericUtf8(path));
}

// Something is at `path` and cannot be read, so it must not be replaced or
// removed: it may be edits nobody has been offered yet.
bool cannotBeRead(const QString &path)
{
    const std::filesystem::path file = seabass::pathFromUtf8(path.toStdString());
    const infrastructure::Looked looked = infrastructure::lookAt(file);
    if (looked.notThere()) {
        return false;
    }
    return !looked.isFile() || !infrastructure::readWholeFile(file).has_value();
}

}  // namespace

StagedEditsStore::StagedEditsStore()
    : StagedEditsStore(fromPath(infrastructure::local::appDataDirectory() / "staged-edits"))
{
}

StagedEditsStore::StagedEditsStore(QString directory) : m_directory(std::move(directory))
{
}

QString StagedEditsStore::pathFor(const QString &libraryId) const
{
    return m_directory + QLatin1Char('/') + QString::fromStdString(application::libraryFileStem(libraryId.toStdString()))
        + QStringLiteral(".json");
}

QString StagedEditsStore::legacyFileFor(const QString &libraryId) const
{
    const std::string stem = application::legacyLibraryFileStem(libraryId.toStdString());
    if (stem.empty()) {
        return {};
    }
    const QString path = m_directory + QLatin1Char('/') + QString::fromStdString(stem) + QStringLiteral(".json");
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    // The old names flattened characters to '_', and a case-insensitive
    // file system matches the name in any case: this may be another
    // stick's file, which stays where it is.
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    return root.value(QStringLiteral("libraryId")).toString() == libraryId ? path : QString();
}

// Removes an older build's file; when that fails, empties it, so the old
// edits cannot come back at the next read(), which treats an empty file as
// absent.
static void removeOrEmpty(const QString &path)
{
    if (QFile::remove(path)) {
        return;
    }
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.close();
    }
}

QString StagedEditsStore::relativeTo(const QString &mountPoint, const QString &path)
{
    const QString root = QDir::fromNativeSeparators(mountPoint);
    const QString file = QDir::fromNativeSeparators(path);
    if (root.isEmpty() || file.isEmpty()) {
        return path;
    }
    const QString prefix = root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/');
    return file.startsWith(prefix) ? file.mid(prefix.size()) : path;
}

QString StagedEditsStore::reroot(const QString &mountPoint, const QString &relative)
{
    if (relative.isEmpty() || mountPoint.isEmpty() || QDir::isAbsolutePath(relative)) {
        return relative;
    }
    const QString root = QDir::fromNativeSeparators(mountPoint);
    return QDir::toNativeSeparators((root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/')) + relative);
}

bool StagedEditsStore::write(const StagedEdits &edits, const QString &mountPoint) const
{
    if (edits.libraryId.isEmpty() || cannotBeRead(pathFor(edits.libraryId))) {
        return false;
    }
    if (edits.requests.empty()) {
        remove(edits.libraryId);
        return true;
    }
    QJsonArray list;
    for (const StagedEditRequest &r : edits.requests) {
        QJsonObject o{{QStringLiteral("kind"), r.kind},
                      {QStringLiteral("playlist"), r.playlist},
                      {QStringLiteral("file"), relativeTo(mountPoint, r.file)},
                      {QStringLiteral("title"), r.title},
                      {QStringLiteral("toIndex"), r.toIndex},
                      {QStringLiteral("newName"), r.newName},
                      {QStringLiteral("anyway"), r.anyway},
                      {QStringLiteral("titles"), r.titles},
                      {QStringLiteral("shown"), r.shown}};
        if (r.kind == QLatin1String("remove") && r.moveKnown) {
            o.insert(QStringLiteral("moveTo"), r.moveTo);
        }
        list.append(o);
    }
    const QJsonObject root{{QStringLiteral("libraryId"), edits.libraryId},
                           {QStringLiteral("stickLabel"), edits.stickLabel},
                           {QStringLiteral("savedAtUtc"), edits.savedAtUtc},
                           {QStringLiteral("appVersion"), edits.appVersion},
                           {QStringLiteral("edits"), list}};
    if (!QDir().mkpath(m_directory)) {
        return false;
    }
    // Whole or not at all: a crash in the middle of this write must not
    // take the snapshot before it along.
    QSaveFile file(pathFor(edits.libraryId));
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        return false;
    }
    // Written under the new name: one kept by an older build is out of
    // date now, and must not come back once these are done.
    if (const QString legacy = legacyFileFor(edits.libraryId); !legacy.isEmpty()) {
        removeOrEmpty(legacy);
    }
    return true;
}

std::optional<StagedEdits> StagedEditsStore::read(const QString &libraryId, const QString &mountPoint) const
{
    if (libraryId.isEmpty()) {
        return std::nullopt;
    }
    QString path = pathFor(libraryId);
    if (!QFile::exists(path)) {
        // Kept by a build from before the names changed (#330): moved to
        // the new name, or read where it is when it cannot be moved.
        if (const QString legacy = legacyFileFor(libraryId); !legacy.isEmpty()) {
            if (!QFile::rename(legacy, path)) {
                path = legacy;
            }
        }
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    StagedEdits edits;
    edits.libraryId = root.value(QStringLiteral("libraryId")).toString();
    edits.stickLabel = root.value(QStringLiteral("stickLabel")).toString();
    edits.savedAtUtc = root.value(QStringLiteral("savedAtUtc")).toString();
    edits.appVersion = root.value(QStringLiteral("appVersion")).toString();
    for (const QJsonValue &value : root.value(QStringLiteral("edits")).toArray()) {
        const QJsonObject o = value.toObject();
        StagedEditRequest r;
        r.kind = o.value(QStringLiteral("kind")).toString();
        r.playlist = o.value(QStringLiteral("playlist")).toString();
        r.file = reroot(mountPoint, o.value(QStringLiteral("file")).toString());
        r.title = o.value(QStringLiteral("title")).toString();
        r.toIndex = o.value(QStringLiteral("toIndex")).toInt(-1);
        r.newName = o.value(QStringLiteral("newName")).toString();
        r.anyway = o.value(QStringLiteral("anyway")).toBool();
        r.titles = o.value(QStringLiteral("titles")).toString();
        r.shown = o.value(QStringLiteral("shown")).toString();
        r.moveTo = o.value(QStringLiteral("moveTo")).toString();
        r.moveKnown = r.kind != QLatin1String("remove") || o.contains(QStringLiteral("moveTo"));
        if (!r.kind.isEmpty()) {
            edits.requests.push_back(r);
        }
    }
    // Another library's file under this name would be another stick's
    // edits: never offered for this one.
    if (edits.requests.empty() || edits.libraryId != libraryId) {
        return std::nullopt;
    }
    return edits;
}

void StagedEditsStore::remove(const QString &libraryId) const
{
    if (!libraryId.isEmpty()) {
        QFile::remove(pathFor(libraryId));
        if (const QString legacy = legacyFileFor(libraryId); !legacy.isEmpty()) {
            removeOrEmpty(legacy);
        }
    }
}

}  // namespace seabass::gui
