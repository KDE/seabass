// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// MediaController::openMusicFolder() and closeMusicFolder() (#553): the
// folders with music in the home's list. They are kept over a restart, are
// no row among the sticks, and are asked for without holding anything up.
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QSettings>

#include <cassert>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>

#include "hang_limit.hpp"
#include "scratch_path.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;
using seabass::gui::MediaController;
using seabass::gui::openSeabassSettings;
using seabass::gui::pathToQString;

namespace
{

QString asQString(const fs::path &path)
{
    return QString::fromStdString(seabass::pathToGenericUtf8(path));
}

QStringList paths(const MediaController &media)
{
    QStringList out;
    for (const QVariant &folder : media.musicFolders()) {
        out << folder.toMap().value(QStringLiteral("path")).toString();
    }
    return out;
}

QVariantMap entry(const MediaController &media, qsizetype at)
{
    const QVariantList folders = media.musicFolders();
    assert(at < folders.size());
    return folders.at(at).toMap();
}

bool there(const MediaController &media, qsizetype at)
{
    return entry(media, at).value(QStringLiteral("there")).toBool();
}

void waitFor(const std::function<bool()> &done, const char *what)
{
    QElapsedTimer waited;
    waited.start();
    while (!done()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (waited.elapsed() > 20000) {
            std::cerr << "waited in vain: " << what << "\n";
            assert(false);
        }
    }
}

void setSettings(const std::function<void(QSettings &)> &write)
{
    QSettings settings = openSeabassSettings();
    settings.clear();
    write(settings);
}

bool oldKeysAreGone()
{
    QSettings settings = openSeabassSettings();
    return !settings.contains(QStringLiteral("openedFolder/path")) && !settings.contains(QStringLiteral("openedFolder/label"))
        && !settings.contains(QStringLiteral("lastMusicFolder"));
}

int libraryRows(MediaController &media)
{
    int rows = 0;
    for (const auto &stick : media.sticksModel()->sticks()) {
        rows += stick.isFolder ? 1 : 0;
    }
    return rows;
}

// A drive that does not answer until it is let go.
struct Hung
{
    std::mutex mutex;
    std::condition_variable changed;
    bool letGo = false;
    int asked = 0;
    int answered = 0;
};

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const fs::path scratch = seabass::testing::scratchRoot() / "music-folders-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");

    const fs::path music = scratch / "Music";
    const fs::path other = scratch / "disk" / "Music";
    const fs::path sets = scratch / "Sets";
    for (const fs::path &folder : {music, other, sets}) {
        fs::create_directories(folder);
    }
    // One with a library: opened as music it is played, not listed as one.
    const fs::path library = scratch / "Library";
    fs::create_directories(library / "PIONEER" / "rekordbox");
    std::ofstream(library / "PIONEER" / "rekordbox" / "export.pdb") << "looked at, not read";

    // Opened, kept over a restart in the order they were, closed.
    {
        MediaController media;
        int told = 0;
        QObject::connect(&media, &MediaController::musicFoldersChanged, [&] { ++told; });
        assert(media.musicFolders().isEmpty());
        assert(media.openMusicFolder(asQString(music)) == asQString(music));
        assert(told == 1);
        assert(entry(media, 0).value(QStringLiteral("name")).toString() == QStringLiteral("Music"));
        assert(entry(media, 0).value(QStringLiteral("detail")).toString().isEmpty() && "one of that name needs no more");
        // With a slash at its end it is the same folder, and so is a file
        // dialog's URL.
        assert(media.openMusicFolder(asQString(sets) + QLatin1Char('/')) == asQString(sets));
        assert(media.openMusicFolder(QUrl::fromLocalFile(asQString(sets)).toString()) == asQString(sets));
        assert(media.openMusicFolder(asQString(library)) == asQString(library));
        assert(paths(media) == QStringList({asQString(music), asQString(sets), asQString(library)}));
        assert(told == 3);
        assert(libraryRows(media) == 0 && "no row among the sticks, not even with a library in it");
        assert(media.openMusicFolder(QString()).isEmpty());
        assert(paths(media).size() == 3);
    }
    {
        MediaController media;
        assert(paths(media) == QStringList({asQString(music), asQString(sets), asQString(library)}));
        assert(libraryRows(media) == 0);
        // One that is not there is none of those not asked for yet.
        const QString gone = asQString(scratch / "never-there");
        assert(media.openMusicFolder(gone) == gone);
        assert(paths(media).size() == 4);
        waitFor([&] { return !there(media, 3); }, "said to be gone");
        media.closeMusicFolder(gone);
        media.closeMusicFolder(asQString(scratch / "not-open"));
        assert(paths(media).size() == 3);
        media.closeMusicFolder(asQString(music) + QLatin1Char('/'));
        assert(paths(media) == QStringList({asQString(sets), asQString(library)}));
        assert(fs::is_directory(music) && "closing deletes nothing");
        media.closeMusicFolder(asQString(library));
    }
    {
        MediaController media;
        assert(paths(media) == QStringList({asQString(sets)}));
        QSettings settings = openSeabassSettings();
        assert(settings.contains(QStringLiteral("openedFolders/1/path")));
        assert(!settings.contains(QStringLiteral("openedFolders/2/path")) && "nothing is left of those closed");
        assert(!settings.contains(QStringLiteral("openedFolders/3/path")));
        media.closeMusicFolder(asQString(sets));
    }
    {
        MediaController media;
        assert(media.musicFolders().isEmpty());
    }
    std::cout << "case 1 (kept over a restart, closed one by one) OK\n";

    // Two of one name say where they are.
    {
        MediaController media;
        media.openMusicFolder(asQString(music));
        media.openMusicFolder(asQString(other));
        assert(entry(media, 0).value(QStringLiteral("name")).toString() == QStringLiteral("Music"));
        assert(entry(media, 0).value(QStringLiteral("detail")).toString() == QStringLiteral("music-folders-test"));
        assert(entry(media, 1).value(QStringLiteral("detail")).toString() == QStringLiteral("disk"));
        media.closeMusicFolder(asQString(other));
        assert(entry(media, 0).value(QStringLiteral("detail")).toString().isEmpty());
        media.closeMusicFolder(asQString(music));
    }
    std::cout << "case 2 (two of one name) OK\n";

    // By a link to it, it is the one that is open; also after a restart.
    {
        const fs::path link = scratch / "Link";
        std::error_code ec;
        fs::create_directory_symlink(music, link, ec);
        if (ec) {
            std::cout << "case 3: no links here (" << ec.message() << ")\n";
        } else {
            {
                MediaController media;
                media.openMusicFolder(asQString(link));
                assert(media.openMusicFolder(asQString(music)) == asQString(link));
                assert(paths(media) == QStringList({asQString(link)}));
            }
            MediaController media;
            waitFor([&] {
                // Known once it was asked for.
                const bool same = media.openMusicFolder(asQString(music)) == asQString(link);
                if (!same) {
                    media.closeMusicFolder(asQString(music));
                }
                return same;
            }, "the link's folder is known after a restart");
            assert(paths(media) == QStringList({asQString(link)}));
            media.closeMusicFolder(asQString(link));
            std::cout << "case 3 (a link to one that is open) OK\n";
        }
    }

    // One that goes stays in the list and says so; asked again it is back.
    {
        MediaController media;
        media.openMusicFolder(asQString(music));
        media.openMusicFolder(asQString(other));
        waitFor([&] { return there(media, 1); }, "both asked for");
        fs::rename(scratch / "disk", scratch / "disk-away");
        int told = 0;
        QObject::connect(&media, &MediaController::musicFoldersChanged, [&] { ++told; });
        media.askForMusicFolders();
        waitFor([&] { return !there(media, 1); }, "gone");
        assert(told == 1);
        assert(there(media, 0));
        {
            MediaController again;
            waitFor([&] { return !there(again, 1); }, "gone at the start");
            assert(paths(again).size() == 2 && "and not forgotten");
        }
        fs::rename(scratch / "disk-away", scratch / "disk");
        media.openMusicFolder(asQString(other));  // as a click on it does
        waitFor([&] { return there(media, 1); }, "back");
        fs::rename(scratch / "disk", scratch / "disk-away");
        media.detect();  // as a drive that goes does
        waitFor([&] { return !there(media, 1); }, "gone with a drive");
        fs::rename(scratch / "disk-away", scratch / "disk");
        media.closeMusicFolder(asQString(other));
        media.closeMusicFolder(asQString(music));
    }
    std::cout << "case 4 (gone and back) OK\n";

    // What was kept before there was a list becomes its first entries, and
    // the old keys go: both set, either one, one folder in both.
    {
        const auto libraryKeys = [&](QSettings &settings, const fs::path &path) {
            settings.setValue(QStringLiteral("openedFolder/path"), QString::fromStdString(seabass::pathToUtf8(path)));
            settings.setValue(QStringLiteral("openedFolder/label"), QStringLiteral("Mine"));
        };
        const auto musicKey = [&](QSettings &settings, const fs::path &path) {
            settings.setValue(QStringLiteral("lastMusicFolder"), asQString(path));
        };
        const auto check = [&](const QStringList &wantedMusic, int wantedLibraries, const char *what) {
            for (int start = 0; start < 2; ++start) {  // and the start after it reads the same from the list
                MediaController media;
                std::cout << "  " << what << ", start " << start + 1 << "\n";
                assert(paths(media) == wantedMusic);
                waitFor([&] { return libraryRows(media) == wantedLibraries; }, what);
                if (wantedLibraries == 1) {
                    for (const auto &stick : media.sticksModel()->sticks()) {
                        assert(!stick.isFolder || (stick.label == "Mine" && stick.mountPoint == seabass::pathToUtf8(library)));
                    }
                }
                assert(oldKeysAreGone());
            }
        };
        setSettings([&](QSettings &settings) {
            libraryKeys(settings, library);
            musicKey(settings, music);
        });
        check({asQString(music)}, 1, "both");
        setSettings([&](QSettings &settings) { libraryKeys(settings, library); });
        check({}, 1, "the library alone");
        setSettings([&](QSettings &settings) { musicKey(settings, music); });
        check({asQString(music)}, 0, "the music alone");
        setSettings([&](QSettings &settings) {
            libraryKeys(settings, library);
            musicKey(settings, library);
        });
        check({asQString(library)}, 1, "one folder in both: a library to work on, and music to play");
        {
            // Closing the music leaves the library open.
            MediaController media;
            waitFor([&] { return libraryRows(media) == 1; }, "the library");
            media.closeMusicFolder(asQString(library));
            media.detectNow();
            assert(paths(media).isEmpty() && libraryRows(media) == 1);
            media.openMusicFolder(asQString(library));
        }

        // Seabass 1.0 started in between writes its key again: that one is
        // the library then, and the music stays.
        {
            QSettings settings = openSeabassSettings();
            settings.setValue(QStringLiteral("openedFolders/size"), 3);
            settings.setValue(QStringLiteral("openedFolders/3/kind"), QStringLiteral("of a newer Seabass"));
            settings.setValue(QStringLiteral("openedFolders/3/path"), asQString(sets));
        }
        const fs::path second = scratch / "Second";
        fs::create_directories(second / "PIONEER" / "rekordbox");
        std::ofstream(second / "PIONEER" / "rekordbox" / "export.pdb") << "looked at, not read";
        {
            QSettings settings = openSeabassSettings();
            libraryKeys(settings, second);
        }
        {
            MediaController media;
            assert(paths(media) == QStringList({asQString(library)}));
            waitFor([&] { return libraryRows(media) == 1; }, "the library 1.0 opened");
            for (const auto &stick : media.sticksModel()->sticks()) {
                assert(!stick.isFolder || stick.mountPoint == seabass::pathToUtf8(second));
            }
            assert(oldKeysAreGone());
            // Closing the one leaves the other.
            media.closeFolder(asQString(second));
            assert(libraryRows(media) == 0);
            assert(paths(media) == QStringList({asQString(library)}));
        }
        {
            MediaController media;
            assert(paths(media) == QStringList({asQString(library)}));
            assert(libraryRows(media) == 0);
        }
        setSettings([](QSettings &) {});
    }
    std::cout << "case 5 (from the settings of before) OK\n";

    // Two that differ in capitals are two folders where the disk has two.
    {
        const fs::path upper = scratch / "Techno";
        const fs::path lower = scratch / "techno";
        fs::create_directories(upper);
        const bool one = !fs::create_directory(lower);
        MediaController media;
        assert(media.openMusicFolder(asQString(upper)) == asQString(upper));
        assert(media.openMusicFolder(asQString(lower)) == asQString(one ? upper : lower));
        assert(paths(media).size() == (one ? 1 : 2));
        assert(MediaController::sameMusicFolder(asQString(upper), asQString(lower)) == one);
        assert(MediaController::sameMusicFolder(asQString(upper), asQString(upper) + QLatin1Char('/')));
        media.closeMusicFolder(asQString(lower));
        assert(paths(media) == (one ? QStringList() : QStringList({asQString(upper)})));
        media.closeMusicFolder(asQString(upper));
        assert(paths(media).isEmpty());
        std::cout << "case 5a (capitals, " << (one ? "one folder" : "two folders") << " here) OK\n";
    }

    // Two Seabass at once: each changes its own entry in the list, and leaves
    // the other's, and those of a newer Seabass, as they are.
    {
        const auto kept = [] {
            QStringList out;
            QSettings settings = openSeabassSettings();
            const int count = settings.beginReadArray(QStringLiteral("openedFolders"));
            for (int i = 0; i < count; ++i) {
                settings.setArrayIndex(i);
                out << settings.value(QStringLiteral("kind")).toString() + QLatin1Char(' ')
                        + QFileInfo(settings.value(QStringLiteral("path")).toString()).fileName();
            }
            settings.endArray();
            return out;
        };
        setSettings([&](QSettings &settings) {
            settings.beginWriteArray(QStringLiteral("openedFolders"), 1);
            settings.setArrayIndex(0);
            settings.setValue(QStringLiteral("kind"), QStringLiteral("newer"));
            settings.setValue(QStringLiteral("path"), QStringLiteral("/x/Newer"));
            settings.setValue(QStringLiteral("more"), 7);
            settings.endArray();
        });
        MediaController a;
        MediaController b;
        assert(a.musicFolders().isEmpty());
        a.openMusicFolder(asQString(music));
        b.openMusicFolder(asQString(sets));
        assert(kept() == QStringList({"newer Newer", "music Music", "music Sets"}));
        assert(a.openFolder(asQString(library)).isEmpty());
        b.openMusicFolder(asQString(other));
        assert(kept() == QStringList({"newer Newer", "music Music", "music Sets", "library Library", "music Music"}));
        a.closeMusicFolder(asQString(music));
        b.closeMusicFolder(asQString(other));
        assert(kept() == QStringList({"newer Newer", "music Sets", "library Library"}));
        a.closeFolder(asQString(library));
        b.openMusicFolder(asQString(sets));  // open already: nothing comes back
        assert(kept() == QStringList({"newer Newer", "music Sets"}));
        // Closed in the one, opened again in the other: it is open.
        MediaController c;
        c.closeMusicFolder(asQString(sets));
        assert(kept() == QStringList({"newer Newer"}));
        b.openMusicFolder(asQString(sets));
        assert(kept() == QStringList({"newer Newer", "music Sets"}));
        QSettings settings = openSeabassSettings();
        assert(settings.value(QStringLiteral("openedFolders/1/more")).toInt() == 7);
        std::cout << "case 5b (two Seabass at once) OK\n";
    }

    // A damaged list neither holds the start up nor shows a folder twice.
    {
        setSettings([&](QSettings &settings) {
            settings.setValue(QStringLiteral("openedFolders/size"), 2000000000);
            for (const char *at : {"1", "2"}) {
                const QString entry = QStringLiteral("openedFolders/") + QLatin1String(at);
                settings.setValue(entry + QStringLiteral("/kind"), QStringLiteral("music"));
                settings.setValue(entry + QStringLiteral("/path"), asQString(music));
            }
        });
        QElapsedTimer took;
        took.start();
        MediaController media;
        assert(paths(media) == QStringList({asQString(music)}));
        media.closeMusicFolder(asQString(music));
        assert(took.elapsed() < 10000);
        MediaController next;
        assert(paths(next).isEmpty() && "closed, both of them");
        setSettings([](QSettings &) {});
        std::cout << "case 5c (a damaged list) OK\n";
    }

    // The one opened last is known at the next start, once it answers: not
    // when it was closed or is gone.
    {
        setSettings([](QSettings &) {});
        const auto starts = [&](const QString &wanted, const char *what) {
            MediaController media;
            assert(media.startMusicFolder().isEmpty() && "not before it answered");
            waitFor([&] { return media.startMusicFolder() == wanted; }, what);
        };
        const auto startsWithNone = [&](const char *what) {
            MediaController media;
            const QString gone = asQString(scratch / "never-there");
            media.openMusicFolder(gone);
            waitFor([&] { return !there(media, media.musicFolders().size() - 1); }, what);
            media.closeMusicFolder(gone);
            assert(media.startMusicFolder().isEmpty());
        };
        startsWithNone("none open");
        {
            MediaController media;
            media.openMusicFolder(asQString(music));
            media.openMusicFolder(asQString(sets));
            media.openMusicFolder(asQString(music));
            assert(media.startMusicFolder().isEmpty() && "that is for the next start");
        }
        starts(asQString(music), "the last one opened, not the last in the list");
        fs::rename(music, scratch / "Music-away");
        {
            MediaController media;
            waitFor([&] { return !there(media, 0); }, "gone");
            assert(media.startMusicFolder().isEmpty());
        }
        fs::rename(scratch / "Music-away", music);
        {
            MediaController media;
            waitFor([&] { return media.startMusicFolder() == asQString(music); }, "back");
            media.closeMusicFolder(asQString(music));
            assert(media.startMusicFolder().isEmpty());
        }
        startsWithNone("closed");
        setSettings([&](QSettings &settings) { settings.setValue(QStringLiteral("lastMusicFolder"), asQString(sets)); });
        starts(asQString(sets), "as the settings of before had it");
        setSettings([](QSettings &) {});
    }
    std::cout << "case 5d (the one to start with) OK\n";

    // A network drive that does not answer: neither opening the window nor
    // the list, nor closing it, waits for it.
    {
        auto hung = std::make_shared<Hung>();
        {
            MediaController before;
            before.openMusicFolder(asQString(music));
        }
        const std::string answers = asQString(other).toStdString();
        MediaController::setFolderIsThereForTesting([hung, answers](const std::string &path) {
            if (path == answers) {
                return false;
            }
            std::unique_lock lock(hung->mutex);
            ++hung->asked;
            hung->changed.notify_all();
            hung->changed.wait(lock, [&] { return hung->letGo; });
            ++hung->answered;
            hung->changed.notify_all();
            return false;
        });
        QElapsedTimer took;
        took.start();
        {
            MediaController media;
            {
                std::unique_lock lock(hung->mutex);
                hung->changed.wait(lock, [&] { return hung->asked > 0; });
            }
            media.openMusicFolder(asQString(sets));
            media.detectNow();
            assert(paths(media).size() == 2);
            assert(there(media, 0) && "not known to be gone");
            assert(media.startMusicFolder().isEmpty() && "nor known to be there");
            // Another folder's answer does not wait for it either.
            media.openMusicFolder(asQString(other));
            waitFor([&] { return !there(media, 2); }, "the folder that answers");
            assert(there(media, 0) && there(media, 1));
        }
        assert(took.elapsed() < 10000);
        std::unique_lock lock(hung->mutex);
        assert(hung->answered == 0 && "it still hangs, and nothing waited");
        hung->letGo = true;
        hung->changed.notify_all();
        hung->changed.wait(lock, [&] { return hung->answered == hung->asked; });
        MediaController::setFolderIsThereForTesting({});
    }
    std::cout << "case 6 (a drive that does not answer) OK\n";

    fs::remove_all(scratch);
    std::cout << "music_folders_test: all cases passed\n";
    return 0;
}
