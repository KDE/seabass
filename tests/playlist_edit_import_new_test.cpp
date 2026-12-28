// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #547: a playlist the track import stages to make is among the playlists
// the editor lists as new, until the import is taken back or saved.
#include <QCoreApplication>
#include <QDir>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <cassert>
#include <iostream>

#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/playlist_edit_controller.hpp"
#include "nothing_else_running.hpp"

using namespace seabass::gui;

namespace {

void stageImport(LibraryEditSession *session, const QString &root, const std::string &playlist, const std::string &file)
{
    auto made = std::make_unique<CreatePlaylistChange>(root, QString(), playlist, QStringList{QStringLiteral("rekordbox")});
    made->stageForImport();
    assert(session->stage(std::move(made)));
    assert(session->stage(std::make_unique<AddToPlaylistChange>(root, QString(), playlist, file, QStringLiteral("t"),
                                                                 QStringList{QStringLiteral("rekordbox")})));
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    assert(dir.isValid());
    const QString root = dir.path();

    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(root));
    assert(session);

    PlaylistEditController controller;
    QSignalSpy changed(&controller, &PlaylistEditController::pendingChanged);
    controller.followSession(root, QString());
    assert(controller.newPlaylists().isEmpty());

    // 1. Staged by the import: listed, and said at once.
    changed.clear();
    stageImport(session, root, "Both", "/a.mp3");
    assert(controller.newPlaylists() == QStringList{QStringLiteral("Both")});
    assert(!changed.isEmpty());

    // 2. A folder name: listed with its slash.
    stageImport(session, root, "Set/Warmup", "/b.mp3");
    assert(controller.newPlaylists().contains(QStringLiteral("Set/Warmup")));

    // 3. The same import staged again: once.
    stageImport(session, root, "Both", "/c.mp3");
    assert(controller.newPlaylists().count(QStringLiteral("Both")) == 1);

    // 4. Tracks added to a playlist that exists: not new.
    assert(session->stage(std::make_unique<AddToPlaylistChange>(root, QString(), "Existing", "/d.mp3", QStringLiteral("t"),
                                                                 QStringList{QStringLiteral("rekordbox")})));
    assert(!controller.newPlaylists().contains(QStringLiteral("Existing")));

    // 5. Taken back: gone, and said.
    changed.clear();
    session->discard();
    assert(controller.newPlaylists().isEmpty());
    assert(!changed.isEmpty());

    std::cout << "playlist_edit_import_new_test OK\n";
    return 0;
}
