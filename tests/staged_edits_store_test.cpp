// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StagedEditsStore on its own, over a directory of its own: Browse's
// staged playlist edits written and read back as they were staged, the
// file gone once nothing is staged, and a track's path re-rooted on the
// mount point the stick has on the day it is read back. The controller
// and the page that offer them back are tst_ScanPageTracks's.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <utility>

#include "gui/edit/staged_edits_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"
#include "scratch_path.hpp"

using seabass::gui::StagedEditRequest;
using seabass::gui::StagedEdits;
using seabass::gui::StagedEditsStore;
namespace fs = std::filesystem;

namespace
{

StagedEdits batch(const QString &mountPoint)
{
    StagedEdits edits;
    edits.libraryId = QStringLiteral("uuid:1234-ABCD/odd:name");
    edits.stickLabel = QStringLiteral("WHALESHARK3");
    edits.savedAtUtc = QStringLiteral("2026-10-17T02:40:00Z");
    edits.appVersion = QStringLiteral("0.8.8");
    edits.requests = {
        {QStringLiteral("create"), QStringLiteral("Fresh Picks"), {}, {}, -1, {}, false},
        {QStringLiteral("add"), QStringLiteral("Fresh Picks"), mountPoint + QStringLiteral("/Contents/a b/1.mp3"),
         QStringLiteral("One"), -1, {}, true},
        {QStringLiteral("move"), QStringLiteral("Peak"), mountPoint + QStringLiteral("/Contents/2.mp3"),
         QStringLiteral("Two"), 3, {}, false},
        {QStringLiteral("rename"), QStringLiteral("Peak"), {}, {}, -1, QStringLiteral("Peak Time"), false},
        {QStringLiteral("remove"), QStringLiteral("Peak Time"), mountPoint + QStringLiteral("/Contents/3.mp3"),
         QStringLiteral("Three"), -1, {}, false},
        {QStringLiteral("delete"), QStringLiteral("Old"), {}, {}, -1, {}, false},
    };
    return edits;
}

}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "staged-edits-store";
    fs::remove_all(scratch);
    const QString directory = QString::fromStdString(seabass::pathToGenericUtf8(scratch / "staged-edits"));
    const StagedEditsStore store(directory);
    const QString mount = QStringLiteral("/media/sebas/WHALESHARK3");

    {
        // Nothing staged, nothing written: not even the directory.
        StagedEdits empty = batch(mount);
        empty.requests.clear();
        assert(store.write(empty, mount));
        assert(!fs::exists(scratch / "staged-edits"));
        assert(!store.read(empty.libraryId, mount).has_value());
        std::cout << "case 1 (an empty batch writes nothing) OK\n";
    }

    {
        const StagedEdits written = batch(mount);
        assert(store.write(written, mount));
        const QString path = store.pathFor(written.libraryId);
        assert(QFile::exists(path));
        assert(path.startsWith(directory + QLatin1Char('/')));
        assert(!path.mid(directory.size() + 1).contains(QLatin1Char('/')));
        // The file name only: on Windows the directory itself starts with
        // "C:" (found by the Windows round on 484304fb). The id has a ':',
        // so a store that did not sanitize would still fail here.
        assert(!path.mid(directory.size() + 1).contains(QLatin1Char(':')));
        const auto read = store.read(written.libraryId, mount);
        assert(read.has_value());
        assert(read->libraryId == written.libraryId);
        assert(read->stickLabel == written.stickLabel);
        assert(read->savedAtUtc == written.savedAtUtc);
        assert(read->appVersion == written.appVersion);
        assert(read->requests.size() == written.requests.size());
        for (std::size_t i = 0; i < written.requests.size(); ++i) {
            // A file comes back in the platform's spelling, as case 4 says
            // and the readers spell a stick's rows.
            auto expected = written.requests[i];
            expected.file = QDir::toNativeSeparators(expected.file);
            if (!(read->requests[i] == expected)) {
                std::cerr << "request " << i << " came back as " << read->requests[i].kind.toStdString() << " "
                          << read->requests[i].file.toStdString() << "\n";
                assert(false);
            }
        }
        std::cout << "case 2 (the batch round-trips, in order) OK\n";

        // On disk the files are the stick's, not this mount's.
        QFile file(path);
        assert(file.open(QIODevice::ReadOnly));
        const QByteArray text = file.readAll();
        // Closed now, not at the end of the block: on Windows a file still
        // open here cannot be replaced, and case 5's write of it fails.
        file.close();
        assert(!text.contains("/media/sebas"));
        assert(text.contains("Contents/a b/1.mp3"));
        std::cout << "case 3 (files are kept relative to the mount point) OK\n";

        // The same stick mounted elsewhere tomorrow.
        const QString elsewhere = QStringLiteral("/run/media/someone/WHALESHARK3");
        const auto moved = store.read(written.libraryId, elsewhere);
        assert(moved.has_value());
        assert(moved->requests[1].file == QDir::toNativeSeparators(elsewhere + QStringLiteral("/Contents/a b/1.mp3")));
        assert(moved->requests[2].file == QDir::toNativeSeparators(elsewhere + QStringLiteral("/Contents/2.mp3")));
        assert(moved->requests[0].file.isEmpty());
        assert(StagedEditsStore::relativeTo(mount, mount + QStringLiteral("/Contents/x.mp3"))
               == QStringLiteral("Contents/x.mp3"));
        assert(StagedEditsStore::relativeTo(mount + QLatin1Char('/'), mount + QStringLiteral("/Contents/x.mp3"))
               == QStringLiteral("Contents/x.mp3"));
        // A path outside the mount point is kept whole, and comes back
        // whole: never glued onto another root.
        assert(StagedEditsStore::relativeTo(mount, QStringLiteral("/elsewhere/x.mp3")) == QStringLiteral("/elsewhere/x.mp3"));
        assert(StagedEditsStore::reroot(elsewhere, QStringLiteral("/elsewhere/x.mp3")) == QStringLiteral("/elsewhere/x.mp3"));
        std::cout << "case 4 (a path re-roots on another mount point) OK\n";

        // Shrunk, then emptied: the file follows, and goes.
        StagedEdits shrunk = written;
        shrunk.requests.resize(2);
        assert(store.write(shrunk, mount));
        assert(store.read(written.libraryId, mount)->requests.size() == 2);
        shrunk.requests.clear();
        assert(store.write(shrunk, mount));
        assert(!QFile::exists(path));
        assert(!store.read(written.libraryId, mount).has_value());
        std::cout << "case 5 (the file goes when the batch is empty) OK\n";
    }

    {
        // Another library's edits, or a torn file, are never offered.
        StagedEdits other = batch(mount);
        assert(store.write(other, mount));
        // Sanitised to the same file name as `other`'s id.
        const QString lookalike = QStringLiteral("uuid:1234-ABCD/odd_name");
        assert(store.pathFor(lookalike) == store.pathFor(other.libraryId));
        assert(!store.read(lookalike, mount).has_value());
        assert(store.read(other.libraryId, mount).has_value());
        QFile torn(store.pathFor(other.libraryId));
        assert(torn.open(QIODevice::WriteOnly | QIODevice::Truncate));
        torn.write("{\"libraryId\": \"uuid:12");
        torn.close();
        assert(!store.read(other.libraryId, mount).has_value());
        store.remove(other.libraryId);
        assert(!QFile::exists(store.pathFor(other.libraryId)));
        std::cout << "case 6 (a torn or foreign file is not offered) OK\n";
    }

    // Staged edits kept under `name`, the way a build before #330 named
    // the file.
    const auto keptUnder = [&](const QString &libraryId, const QString &name) {
        StagedEdits edits = batch(mount);
        edits.libraryId = libraryId;
        assert(store.write(edits, mount));
        const QString old = directory + QLatin1Char('/') + name;
        if (store.pathFor(libraryId) != old) {
            QFile::remove(old);
            assert(QFile::rename(store.pathFor(libraryId), old));
        }
        return old;
    };

    {
        // Ids with an identity of their own keep the file names they have
        // always had (#330): a filesystem UUID, a FAT serial, a Windows
        // volume serial, a folder id.
        for (const QString id : {QStringLiteral("3f2504e0-4f89-11d3-9a0c-0305e82c3301"), QStringLiteral("EB9F-F032"),
                                 QStringLiteral("1A2B3C4D"), QStringLiteral("folder-0123456789abcdef")}) {
            assert(store.pathFor(id) == directory + QLatin1Char('/') + id + QStringLiteral(".json"));
        }
        assert(store.pathFor(QStringLiteral("uuid:1234-ABCD/odd:name"))
               == directory + QStringLiteral("/uuid_1234-ABCD_odd_name.json"));
        std::cout << "case 7 (UUID-keyed files keep their names) OK\n";
    }

    {
        // Sticks keyed by label and capacity: labels that differ only in
        // case, or in a character the old names flattened to '_', keep
        // their staged edits apart, on a case-insensitive file system too.
        for (const auto &[one, two] : {std::pair{QStringLiteral("Main-32000"), QStringLiteral("MAIN-32000")},
                                       std::pair{QStringLiteral("A B-32000"), QStringLiteral("A_B-32000")}}) {
            assert(store.pathFor(one).toLower() != store.pathFor(two).toLower());
            StagedEdits a = batch(mount);
            a.libraryId = one;
            StagedEdits b = batch(mount);
            b.libraryId = two;
            b.requests.resize(1);
            assert(store.write(a, mount));
            assert(store.write(b, mount));
            assert(store.read(one, mount)->requests.size() == a.requests.size());
            assert(store.read(two, mount)->requests.size() == 1);
            a.requests.clear();
            assert(store.write(a, mount));
            assert(!store.read(one, mount).has_value());
            assert(store.read(two, mount).has_value());
            store.remove(two);
        }
        std::cout << "case 8 (label-keyed sticks keep their staged edits apart) OK\n";
    }

    {
        // Kept by an older build under the old name: offered, and moved to
        // the new name.
        const QString old = keptUnder(QStringLiteral("A B-32000"), QStringLiteral("A_B-32000.json"));
        const auto read = store.read(QStringLiteral("A B-32000"), mount);
        assert(read.has_value() && read->libraryId == QStringLiteral("A B-32000"));
        assert(QFile::exists(store.pathFor(QStringLiteral("A B-32000"))));
        assert(!QFile::exists(old));
        assert(store.read(QStringLiteral("A B-32000"), mount).has_value());
        store.remove(QStringLiteral("A B-32000"));
        assert(!store.read(QStringLiteral("A B-32000"), mount).has_value());
        std::cout << "case 9 (an old-named file is taken over) OK\n";
    }

    {
        // Another stick's under the old name this one's would have had:
        // never offered, never moved, never removed. The second is what a
        // case-insensitive file system shows a stick labelled "MAIN" when
        // only "Main" has edits kept.
        const QString foreign = keptUnder(QStringLiteral("A_B-32000"), QStringLiteral("A_B-32000.json"));
        const QString cased = keptUnder(QStringLiteral("Main-32000"), QStringLiteral("MAIN-32000.json"));
        const QByteArray before = [&] {
            QFile f(foreign);
            assert(f.open(QIODevice::ReadOnly));
            return f.readAll();
        }();
        assert(!store.read(QStringLiteral("A B-32000"), mount).has_value());
        assert(!store.read(QStringLiteral("MAIN-32000"), mount).has_value());
        store.remove(QStringLiteral("A B-32000"));
        store.remove(QStringLiteral("MAIN-32000"));
        assert(QFile::exists(foreign) && QFile::exists(cased));
        QFile after(foreign);
        assert(after.open(QIODevice::ReadOnly) && after.readAll() == before);
        std::cout << "case 10 (another stick's old-named file is left alone) OK\n";

    {
        // An empty old-named file (an older file that could not be removed
        // is emptied) is absent: not offered, not moved.
        const QString old = directory + QStringLiteral("/A_B-32000.json");
        QFile::remove(store.pathFor(QStringLiteral("A B-32000")));
        QFile empty(old);
        assert(empty.open(QIODevice::WriteOnly | QIODevice::Truncate));
        empty.close();
        assert(!store.read(QStringLiteral("A B-32000"), mount).has_value());
        assert(QFile::exists(old));
        assert(!QFile::exists(store.pathFor(QStringLiteral("A B-32000"))));
        QFile::remove(old);
        std::cout << "case 10b (an empty old-named file is absent) OK\n";
    }
    }

    {
        // #384: a folder's new order, its titles and its children's apart
        // by U+001F, a "/" inside a title kept whole, the top level empty.
        const QChar sep(u'\x1f');
        StagedEdits edits = batch(mount);
        edits.libraryId = QStringLiteral("order-384");
        edits.requests = {
            {QStringLiteral("order-playlists"), QStringLiteral("Sets") + sep + QStringLiteral("AC/DC"), QString(),
             QStringLiteral("Peak/Time") + sep + QStringLiteral("Warmup"), -1, QStringLiteral("Peak/Time"), false,
             QString(), QStringLiteral("onelibrary")},
            {QStringLiteral("order-playlists"), QString(), QString(), QStringLiteral("B") + sep + QStringLiteral("A"), -1,
             QStringLiteral("B"), false, QString(), QStringLiteral("rekordbox")}};
        assert(store.write(edits, mount));
        const auto read = store.read(edits.libraryId, mount);
        assert(read.has_value() && read->requests.size() == 2);
        assert(read->requests[0] == edits.requests[0] && read->requests[1] == edits.requests[1]);
        assert((read->requests[0].playlist.split(sep) == QStringList{QStringLiteral("Sets"), QStringLiteral("AC/DC")}));
        assert((read->requests[0].title.split(sep) == QStringList{QStringLiteral("Peak/Time"), QStringLiteral("Warmup")}));
        assert(read->requests[1].playlist.isEmpty() && read->requests[1].shown == QStringLiteral("rekordbox"));
        store.remove(edits.libraryId);
        std::cout << "case 11 (a folder's new order round-trips, titles whole) OK\n";
    }

    {
        // #415: kept edits that cannot be read are neither replaced by the
        // next snapshot nor removed by an empty one.
        StagedEdits edits = batch(mount);
        edits.libraryId = QStringLiteral("unreadable-415");
        assert(store.write(edits, mount));
        const std::string path = store.pathFor(edits.libraryId).toStdString();
        seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &asked) {
            return asked == path ? std::optional<std::size_t>(0) : std::nullopt;
        };
        StagedEdits next = edits;
        next.requests = {edits.requests[0]};
        assert(!store.write(next, mount));
        next.requests.clear();
        assert(!store.write(next, mount));
        seabass::infrastructure::readStopsAtForTesting() = {};
        assert(store.read(edits.libraryId, mount)->requests.size() == edits.requests.size());
        assert(store.write(next, mount) && !QFile::exists(store.pathFor(edits.libraryId)));
        std::cout << "case 12 (kept edits that cannot be read are left as they are) OK\n";
    }

    {
        // #564: a removal says which playlist its track is moved to. One of
        // a build before that reads as not known, never as only taken out.
        StagedEdits edits = batch(mount);
        edits.libraryId = QStringLiteral("moves-564");
        StagedEditRequest moved = edits.requests[4];
        moved.moveTo = QStringLiteral("Fresh Picks");
        edits.requests = {edits.requests[1], moved, edits.requests[4]};
        assert(store.write(edits, mount));
        auto read = store.read(edits.libraryId, mount);
        assert(read->requests[1].moveTo == QStringLiteral("Fresh Picks") && read->requests[1].moveKnown);
        assert(read->requests[2].moveTo.isEmpty() && read->requests[2].moveKnown);
        QFile file(store.pathFor(edits.libraryId));
        const bool opened = file.open(QIODevice::ReadOnly);
        assert(opened);
        QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        QJsonArray list = root.value(QStringLiteral("edits")).toArray();
        QJsonObject older = list.at(1).toObject();
        assert(older.contains(QStringLiteral("moveTo")));
        older.remove(QStringLiteral("moveTo"));
        list.replace(1, older);
        root.insert(QStringLiteral("edits"), list);
        const bool reopened = file.open(QIODevice::WriteOnly | QIODevice::Truncate);
        assert(reopened);
        file.write(QJsonDocument(root).toJson());
        file.close();
        read = store.read(edits.libraryId, mount);
        assert(read->requests.size() == 3);
        assert(read->requests[0].moveKnown && !read->requests[1].moveKnown && read->requests[2].moveKnown);
        // Written again it still says that it is not known.
        assert(store.write(*read, mount));
        assert(!store.read(edits.libraryId, mount)->requests[1].moveKnown);
        store.remove(edits.libraryId);
        std::cout << "case 13 (a removal says whether it is half of a move) OK\n";
    }

    fs::remove_all(scratch);
    std::cout << "staged_edits_store_test: all cases passed\n";
    return 0;
}
