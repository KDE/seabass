// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Play Music From a Folder (#458): what is listed of a folder, and how it
// is read, searched and sorted. Real files where the file system or TagLib
// decides, made-up ones where only the order of events does.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include <QAbstractItemModelTester>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QPersistentModelIndex>
#include <QStringList>
#include <QVariantMap>

#include "folder_link.hpp"
#include "folder_music_fixture.hpp"
#include "gui/folder_player_controller.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

namespace fs = std::filesystem;
namespace audio = seabass::test_fixture::audio;
namespace music = seabass::test_fixture::folder_music;
using seabass::application::CancellationToken;
using seabass::application::FileMetadata;
using seabass::gui::FolderPlayerController;
using seabass::gui::folderTrackFor;
using seabass::tests::waitUntil;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

QString asQString(const fs::path &path)
{
    return QString::fromStdString(seabass::pathToGenericUtf8(path));
}

QVariant value(FolderPlayerController &folder, int row, const char *role)
{
    auto *tracks = folder.tracks();
    return tracks->data(tracks->index(row), tracks->roleNames().key(role));
}

QStringList titles(FolderPlayerController &folder)
{
    QStringList all;
    for (int row = 0; row < folder.tracks()->rowCount(); ++row) {
        all << value(folder, row, "title").toString();
    }
    return all;
}

bool finished(FolderPlayerController &folder)
{
    return waitUntil([&] { return !folder.scanning() && !folder.readingTags(); });
}

// A probe that answers from the file's name alone, and holds at one file
// until it is let go.
class MadeUpProbe : public seabass::application::TrackMetadataProbe
{
public:
    std::optional<FileMetadata> read(const std::string &path) override
    {
        const std::string name = path.substr(path.find_last_of('/') + 1);
        if (name == holdAt) {
            holding = true;
            while (!letGo) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        ++reads;
        if (name == throwAt) {
            throw std::runtime_error("this file upsets the reader");
        }
        FileMetadata tags;
        tags.title = titleOf ? titleOf(name) : "Title of " + name;
        tags.artist = "Artist " + std::string(1, name.back());
        tags.durationSeconds = 60.0;
        return tags;
    }
    std::string holdAt;
    std::string throwAt;
    std::function<std::string(const std::string &)> titleOf;
    std::atomic<bool> holding{false};
    std::atomic<bool> letGo{false};
    std::atomic<int> reads{0};
};

FolderPlayerController::Scan madeUpScan(const std::string &folder, int count)
{
    FolderPlayerController::Scan scan;
    scan.opened = true;
    for (int i = 0; i < count; ++i) {
        std::string number = std::to_string(i);
        number.insert(0, 6 - number.size(), '0');
        scan.tracks.push_back(folderTrackFor(folder + "/" + number));
    }
    return scan;
}

void listsRealFiles(const fs::path &scratch)
{
    const fs::path root = scratch / "real";
    music::writeTaggedMp3(root / "z.mp3", "Alpha", "Zed", "One");
    music::writeTaggedMp3(root / "sub" / "y.mp3", "Beta", "Young", "Two", "a picture");
    music::writePlayableWav(root / "no tags.wav");
    audio::writeFile(root / "broken.mp3", "this is no music at all");
    audio::writeFile(root / "o.opus", "not even Opus");
    audio::writeFile(root / "._z.mp3", "what a Mac leaves beside a file");
    audio::writeFile(root / "notes.txt", "no music");

    FolderPlayerController folder;
    QAbstractItemModelTester tester(folder.tracks(), QAbstractItemModelTester::FailureReportingMode::Fatal);
    folder.openFolder(asQString(root));
    check(folder.scanning(), "the folder is read in the background");
    check(finished(folder), "the reading never ended");
    check(folder.errorMessage().isEmpty(), "a folder that opens has no error");
    check(folder.folderName() == QStringLiteral("real"), "the folder's name");
    check(folder.fileCount() == 5, "five files are music, Opus among them, and no other");
    check(!seabass::infrastructure::cleanup::isAudioExtension("o.opus"),
          "the list that decides what may be deleted has no Opus");
#ifdef SEABASS_HAVE_TAGLIB
    check(titles(folder)
              == QStringList({QStringLiteral("broken.mp3"), QStringLiteral("no tags.wav"), QStringLiteral("o.opus"),
                              QStringLiteral("Beta"), QStringLiteral("Alpha")}),
          "by path, with the title, or the file's name where there is none");
    const int alpha = folder.rowOf(asQString(root / "z.mp3"));
    check(alpha == 4, "the row of a file");
    check(value(folder, alpha, "artist").toString() == QStringLiteral("Zed"), "the artist");
    check(value(folder, alpha, "album").toString() == QStringLiteral("One"), "the album");
    check(value(folder, alpha, "durationSeconds").toDouble() > 5.0, "the length");
    check(value(folder, 3, "artworkPath").toString() == QUrl::fromLocalFile(asQString(root / "sub" / "y.mp3")).toString(),
          "a file with a cover inside stands for its cover");
    check(value(folder, alpha, "artworkPath").toString().isEmpty() && value(folder, 0, "artworkPath").toString().isEmpty(),
          "a file without one is asked for none");
    check(value(folder, 1, "durationSeconds").toDouble() > 50.0, "the length of a file without tags");
    check(value(folder, 0, "durationSeconds").toDouble() == 0.0, "a broken file has no length");
    check(folder.tagsDone() == 5, "every file was looked at");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("2 files could not be read")),
          "the broken files are said");

    folder.sortByColumn(QStringLiteral("artist"));
    check(titles(folder).mid(3) == QStringList({QStringLiteral("Beta"), QStringLiteral("Alpha")}), "by artist");
    folder.sortByColumn(QStringLiteral("artist"));
    check(titles(folder).first() == QStringLiteral("Alpha") && !folder.sortAscending(), "by artist, the other way");
    folder.sortByColumn(QStringLiteral("artist"));
    check(folder.sortField().isEmpty() && titles(folder).first() == QStringLiteral("broken.mp3"), "by path again");
    folder.setSearchText(QStringLiteral("  zed  ALPHA "));
    check(titles(folder) == QStringList(QStringLiteral("Alpha")), "every word, wherever it is, in any case");
    folder.setSearchText(QStringLiteral("nothing has this"));
    check(folder.tracks()->rowCount() == 0 && folder.fileCount() == 5, "a search without a match");
#endif
}

bool playlistRead(FolderPlayerController &folder)
{
    return waitUntil([&] { return !folder.readingPlaylist() && !folder.readingTags(); });
}

// The playlist files of the folder, and what one lists: its tracks, in its
// order, from wherever they are, and a word on each it leaves out.
void listsAPlaylist(const fs::path &scratch)
{
    const fs::path root = scratch / "playlists" / "music";
    const fs::path outside = scratch / "playlists" / "elsewhere";
    for (const char *name : {"a.mp3", "b.mp3", "c.mp3", "sub/d.mp3"}) {
        music::writeTaggedMp3(root / name, std::string("Title ") + name, "Artist", "Album");
    }
    music::writeTaggedMp3(outside / "far.mp3", "From Afar", "Artist", "Album");
    audio::writeFile(outside / "o.opus", "not even Opus");
    audio::writeFile(outside / "cover.jpg", "no music");
    audio::writeFile(root / "Late Set.m3u8",
                     "#EXTM3U\nsub/d.mp3\nc.mp3\n../elsewhere/far.mp3\nC.MP3\ngone.mp3\n#EXTINF:10,Lost Song\nlost.mp3\n"
                     "one.mp3\ntwo.mp3\nhttp://example.org/radio\nother.m3u\n../elsewhere/cover.jpg\n"
                     "../elsewhere/far.mp3\n\\\\server\\share\\s.mp3\na.mp3\n../elsewhere/o.opus\n");
    audio::writeFile(root / "early set.pls", "[playlist]\nFile1=b.mp3\nNumberOfEntries=1\n");
    audio::writeFile(root / "sub" / "Early Set.m3u", "d.mp3\n");
    audio::writeFile(root / "sub" / "._Early Set.m3u", "what a Mac leaves beside a file");
    audio::writeFile(root / "none.m3u", "gone.mp3\n");
    audio::writeFile(root / "no playlist.xspf", "this is no XML");

    FolderPlayerController folder;
    QAbstractItemModelTester tester(folder.tracks(), QAbstractItemModelTester::FailureReportingMode::Fatal);
    int listings = 0;
    QObject::connect(&folder, &FolderPlayerController::playlistsChanged, &folder, [&] { ++listings; });
    folder.openFolder(asQString(root));
    check(finished(folder), "the reading never ended");
    check(listings == 2, "the playlists are told of again with every batch of tags");
    QStringList names;
    for (const QVariant &playlist : folder.playlists()) {
        const QVariantMap one = playlist.toMap();
        names << one.value(QStringLiteral("name")).toString() + QLatin1Char('|') + one.value(QStringLiteral("detail")).toString();
    }
    check(names
              == QStringList({QStringLiteral("early set|early set.pls"), QStringLiteral("Early Set|sub/Early Set.m3u"),
                              QStringLiteral("Late Set|"), QStringLiteral("no playlist|"), QStringLiteral("none|")}),
          "by name, and where two of one name are: " + names.join(QLatin1Char(' ')).toStdString());
    check(folder.playlistPath().isEmpty() && folder.listCount() == 4, "all of the folder comes first");

#ifdef SEABASS_HAVE_TAGLIB
    folder.sortByColumn(QStringLiteral("title"));
    folder.choosePlaylist(asQString(root / "Late Set.m3u8"));
    check(folder.playlistPath() == asQString(root / "Late Set.m3u8") && folder.tracks()->rowCount() == 0,
          "another list goes by the playlist's name until it is read");
    check(playlistRead(folder), "the playlist is never read");
    check(folder.sortField().isEmpty(), "a sort hides the playlist's own order");
    check(titles(folder)
              == QStringList({QStringLiteral("Title sub/d.mp3"), QStringLiteral("Title c.mp3"), QStringLiteral("From Afar"),
                              QStringLiteral("Title a.mp3"), QStringLiteral("o.opus")}),
          "the playlist's tracks, in its order, each once: " + titles(folder).join(QLatin1Char('|')).toStdString());
    check(folder.listCount() == 5 && folder.fileCount() == 4, "what is outside is not the folder's");
    check(folder.tagsDone() == 6 && folder.tagsWanted() == 6, "the tags outside the folder are not read");
    check(folder.playlistError().isEmpty(), "a playlist with tracks has no error");
    const QStringList notes = folder.notes();
    check(notes.size() == 5 && notes.at(0).startsWith(QStringLiteral(
              "4 tracks of this playlist were not found: gone.mp3, Lost Song, one.mp3 and 1 more. They may have"))
              && notes.at(1).startsWith(QStringLiteral("1 track is on a network server"))
              && notes.at(2).startsWith(QStringLiteral("1 internet stream was left out"))
              && notes.at(3).startsWith(QStringLiteral("2 entries were left out"))
              && notes.at(4).startsWith(QStringLiteral("2 tracks are in this playlist more than once")),
          "what is left out is said: " + notes.join(QLatin1Char('|')).toStdString());

    {
        // A track on a stick that is being restored is listed, and not opened.
        auto &gate = seabass::infrastructure::StickJobGate::instance();
        const auto restored = gate.hold(outside, "restore", &seabass::infrastructure::stickJobPathMatches);
        gate.setReadsRefused(outside, true);
        FolderPlayerController other;
        other.openFolder(asQString(root));
        check(finished(other), "the reading never ended");
        other.choosePlaylist(asQString(root / "Late Set.m3u8"));
        check(playlistRead(other), "the playlist with a track on a stick being restored is never read");
        const QStringList listed = titles(other);
        check(listed.size() == 5 && listed.at(2) == QStringLiteral("far.mp3") && listed.at(3) == QStringLiteral("Title a.mp3"),
              "a stick being restored is read: " + listed.join(QLatin1Char('|')).toStdString());
    }

    folder.sortByColumn(QStringLiteral("title"));
    check(titles(folder).first() == QStringLiteral("From Afar"), "a playlist sorts as the folder does");
    folder.setSearchText(QStringLiteral("title"));
    check(folder.tracks()->rowCount() == 3 && folder.listCount() == 5, "a search looks in the playlist only");
    // A list to go on with is the playlist's, and says so.
    const std::unique_ptr<seabass::gui::FolderTrackListModel> whole(folder.listToGoOnWith(asQString(outside / "far.mp3")));
    check(whole && whole->rowCount() == 5 && whole->playlistPath() == folder.playlistPath(),
          "the list to go on with is not the whole playlist");
    check(folder.listToGoOnWith(asQString(root / "b.mp3")) == nullptr, "a track that is not in the playlist goes on in it");
    folder.setSearchText(QString());

    folder.choosePlaylist(QString());
    check(folder.listCount() == 4 && titles(folder).first() == QStringLiteral("Title a.mp3") && folder.notes().isEmpty(),
          "all of the folder again, without what is outside it or the playlist's notes: "
              + folder.notes().join(QLatin1Char('|')).toStdString());
    check(folder.rowOf(asQString(outside / "far.mp3")) < 0, "a track outside is on no row");
    folder.sortByColumn(QStringLiteral("title"));
    folder.choosePlaylist(QString());
    check(folder.sortField() == QStringLiteral("title"), "the list there already loses its sort");
#endif

    // Read anew each time.
    folder.choosePlaylist(asQString(root / "early set.pls"));
    check(playlistRead(folder) && folder.listCount() == 1, "a playlist of one");
    audio::writeFile(root / "early set.pls", "[playlist]\nFile1=b.mp3\nFile2=a.mp3\nNumberOfEntries=2\n");
    folder.choosePlaylist(asQString(root / "early set.pls"));
    check(playlistRead(folder) && folder.listCount() == 2, "a playlist changed since is not read again");

    folder.choosePlaylist(asQString(root / "none.m3u"));
    check(playlistRead(folder) && folder.listCount() == 0 && !folder.playlistError().isEmpty() && folder.notes().size() == 1,
          "a playlist with nothing to play says so");
    folder.choosePlaylist(asQString(root / "no playlist.xspf"));
    check(playlistRead(folder) && folder.playlistError().startsWith(QStringLiteral("This playlist file is damaged or of a kind")),
          "why a playlist was not read: " + folder.playlistError().toStdString());
    // In the words of this page, for each way a file is refused.
    for (const auto &[bytes, said] : std::initializer_list<std::pair<std::string, const char *>>{
             {"a.mp3\n" + std::string(40 * 1024, 'x') + "\n", "This playlist is too large"},
             {"#EXTM3U\n#EXT-X-VERSION:3\npart1.ts\n", "This playlist is an internet stream."},
             {"#EXTM3U\n", "This playlist is empty."}}) {
        audio::writeFile(root / "refused.m3u", bytes);
        folder.choosePlaylist(asQString(root / "refused.m3u"));
        check(playlistRead(folder) && folder.playlistError().startsWith(QLatin1String(said)),
              std::string(said) + ": " + folder.playlistError().toStdString());
    }
    // A long name, with lines of its own, is one short piece of the note.
    audio::writeFile(root / "refused.m3u", "#EXTINF:10," + std::string("Two\tWords ") + std::string(200, 'y') + "\ngone.mp3\na.mp3\n");
    folder.choosePlaylist(asQString(root / "refused.m3u"));
    check(playlistRead(folder) && folder.notes().size() == 1 && folder.notes().at(0).contains(QStringLiteral(": Two Words yyy"))
              && folder.notes().at(0).contains(QStringLiteral("yyy...")) && folder.notes().at(0).size() < 200,
          "a long name is shortened: " + folder.notes().join(QLatin1Char('|')).toStdString());
    fs::remove(root / "refused.m3u");
#if !defined(_WIN32)
    // Named by way of a link into the folder: played as one from elsewhere,
    // without asking the disk where each file of the folder really is.
    fs::create_directory_symlink(root, outside / "link");
    audio::writeFile(root / "linked.m3u", "../elsewhere/link/a.mp3\n");
    folder.choosePlaylist(asQString(root / "linked.m3u"));
    check(playlistRead(folder) && folder.listCount() == 1 && folder.rowOf(asQString(outside / "link" / "a.mp3")) == 0,
          "a track named by way of a link is not in the list");
    fs::remove(outside / "link");
    fs::remove(root / "linked.m3u");
    // A folder on a server: what is beside it there is not asked about, and
    // not said to be gone. Two slashes, which this system reads as one.
    audio::writeFile(root / "beside.m3u", "../elsewhere/far.mp3\na.mp3\ngone.mp3\n");
    folder.openFolder(QLatin1Char('/') + asQString(root));
    check(finished(folder), "the reading never ended");
    folder.choosePlaylist(QLatin1Char('/') + asQString(root / "beside.m3u"));
    check(playlistRead(folder) && folder.listCount() == 1 && folder.notes().size() == 2
              && folder.notes().at(0).startsWith(QStringLiteral("1 track of this playlist was not found: gone.mp3."))
              && folder.notes().at(1).startsWith(QStringLiteral("1 track is on a network server")),
          "beside a folder on a server: " + folder.notes().join(QLatin1Char('|')).toStdString());
    fs::remove(root / "beside.m3u");
#endif
    folder.openFolder(asQString(root / "sub"));
    check(finished(folder) && folder.playlistPath().isEmpty() && folder.playlistError().isEmpty() && folder.playlists().size() == 1,
          "a playlist stays for the next folder");
}

// Files, folders and playlist files dropped on the window.
void listsWhatIsDropped(const fs::path &scratch)
{
    const fs::path root = scratch / "dropped";
    for (const char *name : {"b.mp3", "a.mp3", "in/d.mp3", "in/c.mp3", "listed.mp3"}) {
        audio::writeFile(root / name, "no tags");
    }
    audio::writeFile(root / "cover.jpg", "no music");
    audio::writeFile(root / "set.m3u8", "listed.mp3\ngone.mp3\na.mp3\n");

    FolderPlayerController folder;
    QAbstractItemModelTester tester(folder.tracks(), QAbstractItemModelTester::FailureReportingMode::Fatal);
    QStringList folders;
    int told = 0;
    QObject::connect(&folder, &FolderPlayerController::droppedFolder, &folder, [&](const QString &path) { folders << path; });
    QObject::connect(&folder, &FolderPlayerController::droppedListed, &folder, [&] { ++told; });

    // A mix, in the order it was dropped, each track once.
    folder.sortByColumn(QStringLiteral("title"));
    folder.openDropped({asQString(root / "b.mp3"), asQString(root / "in"), asQString(root / "cover.jpg"),
                        asQString(root / "set.m3u8"), asQString(root / "b.mp3"), asQString(root / "away.mp3")});
    check(folder.scanning() && folder.dropped() && folder.folderPath().isEmpty(), "a drop is looked at in the background");
    check(finished(folder), "the drop is never listed");
    check(titles(folder)
              == QStringList({QStringLiteral("b.mp3"), QStringLiteral("c.mp3"), QStringLiteral("d.mp3"),
                              QStringLiteral("listed.mp3"), QStringLiteral("a.mp3")}),
          "dropped files, in their order: " + titles(folder).join(QLatin1Char('|')).toStdString());
    check(told == 1 && folders.isEmpty() && folder.listed() && folder.errorMessage().isEmpty(), "told once, to be played");
    const QString notes = folder.notes().join(QLatin1Char('|'));
    check(notes.contains(QStringLiteral("2 tracks were not found: gone.mp3, away.mp3."))
              && notes.contains(QStringLiteral("1 file was left out: not a music file.")),
          "what is left out is said: " + notes.toStdString());

    // One folder alone is only told.
    folder.openDropped({asQString(root / "in")});
    check(finished(folder), "the folder is never told");
    check(folders == QStringList(asQString(root / "in")) && told == 1 && folder.tracks()->rowCount() == 0, "a folder opens as one");

    // Nothing to play, and the folder after it starts without its words.
    folder.openDropped({asQString(root / "cover.jpg")});
    check(finished(folder), "the picture is never refused");
    check(told == 1 && !folder.listed() && folder.errorMessage().contains(QStringLiteral("no music to play")), "a picture is no music");
    folder.openFolder(asQString(root / "in"));
    check(finished(folder), "the folder is never listed");
    check(!folder.dropped() && folder.errorMessage().isEmpty() && folder.notes().size() == 1, "a drop's words stay for a folder");

    // Addresses have no file: they are counted, also beside one folder.
    folder.openDropped({asQString(root / "in")}, 2);
    check(finished(folder), "the folder beside addresses is never listed");
    check(folders.size() == 1 && told == 2 && folder.fileCount() == 2, "a folder beside addresses is a list");
    check(folder.notes().size() == 2 && folder.notes().first().startsWith(QStringLiteral("2 web or network addresses were left out")),
          "addresses are counted: " + folder.notes().join(QLatin1Char('|')).toStdString());
    told = 1;

    // The playlists in a folder are that folder's page's.
    audio::writeFile(root / "in" / "set.m3u", "c.mp3\n");
    folder.openDropped({asQString(root / "in"), asQString(root / "a.mp3")});
    check(finished(folder), "a folder with a playlist is never listed");
    check(titles(folder).size() == 3 && folder.notes().first().startsWith(QStringLiteral("1 playlist is not shown: it is in a dropped folder.")),
          "a playlist left out is said: " + folder.notes().join(QLatin1Char('|')).toStdString());
    fs::remove(root / "in" / "set.m3u");
    told = 1;

#if !defined(_WIN32)
    // Nothing ever comes out of a pipe, whatever it is called.
    for (const char *name : {"pipe.mp3", "pipe.m3u8"}) {
        check(::mkfifo((root / name).c_str(), 0600) == 0, "a pipe is made");
    }
    folder.openDropped({asQString(root / "pipe.mp3"), asQString(root / "pipe.m3u8"), asQString(root / "a.mp3")});
    check(finished(folder), "a pipe is read");
    check(titles(folder) == QStringList(QStringLiteral("a.mp3")) && folder.notes().first().startsWith(QStringLiteral("2 files were left out")),
          "a pipe is no music: " + folder.notes().join(QLatin1Char('|')).toStdString());
    told = 1;
#endif

    // Another folder chosen meanwhile: the drop is not told.
    folder.openDropped({asQString(root / "a.mp3")});
    folder.stop();
    check(finished(folder) && !folder.scanning() && told == 1, "a drop is stopped as a folder is");
}

#if defined(__linux__)
// Names that differ in capitals only, where the disk can have both: an entry
// that fits either plays one of them, and that one is on one row.
void listsEitherOfTwo(const fs::path &scratch)
{
    const fs::path root = scratch / "either";
    audio::writeFile(root / "t.mp3", "one");
    audio::writeFile(root / "T.mp3", "two");
    audio::writeFile(root / "list.m3u", "t.MP3\nt.mp3\nT.mp3\n");
    FolderPlayerController folder;
    folder.openFolder(asQString(root));
    check(finished(folder), "the reading never ended");
    folder.choosePlaylist(asQString(root / "list.m3u"));
    check(playlistRead(folder) && folder.listCount() == 2, "one file is on two rows, or on none");
}
#endif

// The last one chosen counts, however late the answer to another comes.
void takesTheLastPlaylistChosen()
{
    FolderPlayerController folder;
    folder.setProbeForTesting(std::make_shared<MadeUpProbe>());
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 3); });
    folder.openFolder(QStringLiteral("/made/up"));
    check(finished(folder), "the reading never ended");
    folder.choosePlaylist(QStringLiteral("/made/up/gone.m3u"));
    check(folder.readingPlaylist(), "a playlist is read in the background");
    folder.choosePlaylist(QString());
    check(!folder.readingPlaylist() && folder.listCount() == 3, "all of the folder waits for a playlist");
    waitUntil([] { return false; }, 200);
    check(folder.listCount() == 3 && folder.playlistError().isEmpty(), "a playlist given up is shown all the same");
    folder.choosePlaylist(QStringLiteral("/made/up/gone.m3u"));
    folder.openFolder(QStringLiteral("/made/other"));
    check(!folder.readingPlaylist(), "a playlist is read on for the folder left");
    check(finished(folder), "the reading never ended");
    waitUntil([] { return false; }, 200);
    check(folder.listCount() == 3 && folder.playlistPath().isEmpty() && folder.playlistError().isEmpty(),
          "a playlist of the folder left is shown in the next");

    // Its stick pulled as it is read.
    folder.openFolder(QStringLiteral("/media/dj/STICK/music"));
    check(finished(folder), "the reading never ended");
    folder.choosePlaylist(QStringLiteral("/media/dj/STICK/music/gone.m3u"));
    seabass::gui::StickEvents::instance().announceStickGone(QStringLiteral("/media/dj/STICK"));
    check(!folder.readingPlaylist() && folder.playlistError().contains(QStringLiteral("its stick was removed"))
              && folder.notes().size() == 1,
          "a stick pulled during a playlist is not said: " + folder.playlistError().toStdString());
}

void findsAccents(const fs::path &scratch)
{
    // One name as Linux writes it, one as a Mac does.
    const fs::path root = scratch / seabass::pathFromUtf8("M\xc3\xbcsik");
    audio::writeFile(root / seabass::pathFromUtf8("K\xc3\xb6lsch.mp3"), "x");
    audio::writeFile(root / seabass::pathFromUtf8("Bjo\xcc\x88rk.mp3"), "x");
    FolderPlayerController folder;
    folder.openFolder(asQString(root));
    check(finished(folder), "the reading never ended");
    check(folder.fileCount() == 2, "files with accents are listed");
    folder.setSearchText(QString::fromUtf8("K\xc3\x96LSCH"));
    check(folder.tracks()->rowCount() == 1, "found in capitals");
    folder.setSearchText(QString::fromUtf8("bj\xc3\xb6rk"));
    check(folder.tracks()->rowCount() == 1, "found however the accent is stored");
}

void saysWhatItCannotRead(const fs::path &scratch)
{
    const fs::path root = scratch / "unreadable";
    fs::create_directories(root / "empty");
    audio::writeFile(root / "a file.mp3", "x");

    FolderPlayerController folder;
    folder.openFolder(asQString(root / "gone"));
    check(finished(folder), "the reading never ended");
    check(folder.errorMessage().contains(QStringLiteral("gone")) && !folder.listed(), "a folder that is gone is said");
    folder.openFolder(asQString(root / "a file.mp3"));
    check(finished(folder), "the reading never ended");
    check(!folder.errorMessage().isEmpty() && !folder.listed(), "a file is no folder");
    folder.openFolder(asQString(root / "empty"));
    check(finished(folder), "the reading never ended");
    check(folder.errorMessage().isEmpty() && folder.listed() && folder.fileCount() == 0,
          "an empty folder is no error, and is told from one not read yet");

    // A part that cannot be read, as the walk tells it.
    folder.setProbeForTesting(std::make_shared<MadeUpProbe>());
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) {
        auto scan = madeUpScan(at, 2);
        scan.incomplete = true;
        return scan;
    });
    folder.openFolder(QStringLiteral("/made/up"));
    check(finished(folder), "the reading never ended");
    check(folder.fileCount() == 2 && folder.errorMessage().isEmpty(), "what can be read is listed");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("Some of this folder")),
          "and the rest is said");
    // The next folder starts without the last one's notes.
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 1); });
    folder.openFolder(QStringLiteral("/made/up/too"));
    check(finished(folder) && folder.notes().isEmpty(), "a note stayed for the next folder");
}

void survivesALinkLoop(const fs::path &scratch)
{
    if (seabass::testing::diskHoldsNoLinks(scratch)) {
        std::cout << "a link in the folder and a link as the folder: NOT CHECKED here, this disk holds no links\n";
        return;
    }
    const fs::path root = scratch / "loop";
    audio::writeFile(root / "in" / "one.mp3", "x");
    const std::string why = seabass::testing::linkFolder(root, root / "in" / "round");
    check(why.empty(), "a check that cannot make its link has checked nothing: " + why);
    FolderPlayerController folder;
    folder.openFolder(asQString(root));
    check(finished(folder), "a link to the folder itself is walked for ever");
    check(folder.fileCount() == 1, "the file is listed once");
    check(!folder.notes().isEmpty() && folder.notes().first().startsWith(QStringLiteral("1 file or folder was left out: it is a link")),
          "the link is said");
    seabass::testing::unlinkFolder(root / "in" / "round");

    // A link chosen as the folder itself is followed.
    const fs::path door = scratch / "door";
    const std::string whyNot = seabass::testing::linkFolder(root, door);
    check(whyNot.empty(), "a check that cannot make its link has checked nothing: " + whyNot);
    folder.openFolder(asQString(door));
    check(finished(folder) && folder.fileCount() == 1, "a link chosen as the folder is not opened");
    seabass::testing::unlinkFolder(door);
}

void stopsAndStartsAgain()
{
    auto letGo = std::make_shared<std::atomic<bool>>(false);
    auto toldToStop = std::make_shared<std::atomic<bool>>(false);
    FolderPlayerController folder;
    const auto probe = std::make_shared<MadeUpProbe>();
    folder.setProbeForTesting(probe);
    // The first folder answers only once let go, as a sleeping server does.
    folder.setScannerForTesting([letGo, toldToStop](const std::string &at, const CancellationToken &cancel) {
        while (at == "/slow" && !*letGo) {
            *toldToStop = cancel.cancelled();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return madeUpScan(at, at == "/slow" ? 7 : 3);
    });
    folder.openFolder(QStringLiteral("/slow"));
    folder.openFolder(QStringLiteral("/quick"));
    check(finished(folder), "the second folder waits for the first");
    check(folder.fileCount() == 3, "the second folder is listed");
    check(waitUntil([&] { return toldToStop->load(); }), "the first was never told to stop");
    *letGo = true;
    waitUntil([] { return false; }, 200);  // its late answer, if it comes at all
    check(folder.fileCount() == 3 && folder.folderPath() == QStringLiteral("/quick"), "the first folder's late answer was taken");

    *letGo = false;
    folder.openFolder(QStringLiteral("/slow"));
    folder.stop();
    check(!folder.scanning() && !folder.listed(), "stopping while the files are looked for");
    *letGo = true;

    // Stopped among the tags: what is listed stays, and no more is read.
    probe->reads = 0;
    probe->holdAt = "000001";
    folder.openFolder(QStringLiteral("/quick"));
    check(waitUntil([&] { return probe->holding.load(); }), "the tags are never read");
    folder.stop();
    check(!folder.readingTags() && folder.fileCount() == 3, "stopping among the tags");
    probe->letGo = true;
    waitUntil([] { return false; }, 200);
    check(probe->reads == 2, "the reading went on after it was stopped");
}

// A folder on a stick that is pulled: the reading ends there and then, and
// what it could not read is not laid to the files.
void endsWithItsStick()
{
    auto letGo = std::make_shared<std::atomic<bool>>(false);
    auto toldToStop = std::make_shared<std::atomic<bool>>(false);
    FolderPlayerController folder;
    const auto probe = std::make_shared<MadeUpProbe>();
    folder.setProbeForTesting(probe);
    folder.setScannerForTesting([letGo, toldToStop](const std::string &at, const CancellationToken &cancel) {
        while (!*letGo) {
            *toldToStop = cancel.cancelled();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return madeUpScan(at, 3);
    });
    auto &sticks = seabass::gui::StickEvents::instance();
    folder.openFolder(QStringLiteral("/media/dj/STICK/music"));
    sticks.announceStickGone(QStringLiteral("/media/dj/OTHER"));
    check(folder.scanning(), "another stick ended the search");
    sticks.announceStickGone(QStringLiteral("/media/dj/STICK"));
    check(!folder.scanning() && !folder.listed(), "the search goes on without its stick");
    check(folder.errorMessage().startsWith(QStringLiteral("The stick with this folder was removed")),
          "a stick pulled during the search is not said: " + folder.errorMessage().toStdString());
    check(waitUntil([&] { return toldToStop->load(); }), "the search was never told to stop");
    *letGo = true;

    probe->holdAt = "000001";
    folder.openFolder(QStringLiteral("/media/dj/STICK/music"));
    check(waitUntil([&] { return probe->holding.load(); }), "the tags are never read");
    sticks.announceStickGone(QStringLiteral("/media/dj/STICK"));
    check(!folder.readingTags() && folder.fileCount() == 3 && folder.errorMessage().isEmpty(),
          "the reading of tags goes on without its stick, or the list went with it");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("The stick with this folder was removed")),
          "a stick pulled among the tags is not said");
    probe->letGo = true;
    probe->holdAt.clear();
    folder.openFolder(QStringLiteral("/media/dj/STICK/music"));
    check(finished(folder) && folder.notes().isEmpty(), "the note stayed once the folder was opened again");
}

// Dropped from two sticks: either of them ends the reading when it goes.
void endsWithEitherStickOfADrop(const fs::path &scratch)
{
    const fs::path one = scratch / "sticks" / "ONE";
    const fs::path two = scratch / "sticks" / "TWO";
    fs::create_directories(one / "music");
    fs::create_directories(two / "music");
    const QStringList paths{asQString(one / "music"), asQString(two / "music")};
    FolderPlayerController folder;
    auto probe = std::make_shared<MadeUpProbe>();
    folder.setProbeForTesting(probe);
    auto letGo = std::make_shared<std::atomic<bool>>(false);
    folder.setScannerForTesting([letGo](const std::string &at, const CancellationToken &) {
        while (!*letGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return madeUpScan(at, 3);
    });
    auto &sticks = seabass::gui::StickEvents::instance();
    folder.openDropped(paths);
    sticks.announceStickGone(asQString(scratch / "sticks" / "THREE"));
    check(folder.scanning(), "another stick ended the drop");
    sticks.announceStickGone(asQString(two));
    check(!folder.scanning() && !folder.listed(), "the drop goes on without its second stick");
    check(folder.errorMessage().startsWith(QStringLiteral("A stick with this music was removed")),
          "a second stick pulled during the search is not said: " + folder.errorMessage().toStdString());
    *letGo = true;

    probe->holdAt = "000001";
    folder.openDropped(paths);
    check(waitUntil([&] { return probe->holding.load(); }), "the tags are never read");
    sticks.announceStickGone(asQString(two));
    check(!folder.readingTags() && folder.fileCount() == 6, "the tags are read on without the second stick");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("A stick with music in this list was removed")),
          "a second stick pulled among the tags is not said: " + folder.notes().join(QLatin1Char('|')).toStdString());
    probe->letGo = true;
}

// Made on another computer: its tracks are looked for where the playlist is
// now, whether it is dropped or chosen in its folder.
void findsWhatLiesWithAPlaylist(const fs::path &scratch)
{
    const fs::path root = scratch / "from elsewhere";
    for (const char *name : {"one.mp3", "deep/two.mp3", "two.mp3", "three.mp3", "four.mp3"}) {
        audio::writeFile(root / name, "no tags");
    }
    audio::writeFile(root / "cover.jpg", "no music");
    audio::writeFile(root / "set.m3u8", "C:\\Users\\dj\\Set\\one.mp3\n"
                                        "C:\\Users\\dj\\Set\\deep\\two.mp3\n"
                                        "/Users/dj/Set/three.mp3\n"
                                        "\\\\server\\share\\four.mp3\n"
                                        "D:\\other\\one.mp3\n"
                                        "C:\\Users\\dj\\Set\\cover.jpg\n"
                                        "C:\\Users\\dj\\Set\\gone.mp3\n");
    const QStringList expected{QStringLiteral("one.mp3"), QStringLiteral("two.mp3"), QStringLiteral("three.mp3"),
                               QStringLiteral("four.mp3")};
    FolderPlayerController folder;
    const auto twoIsTheDeepOne = [&] { return folder.rowOf(asQString(root / "deep" / "two.mp3")) == 1; };
    folder.openDropped({asQString(root / "set.m3u8")});
    check(finished(folder), "the playlist is never listed");
    check(titles(folder) == expected && twoIsTheDeepOne(),
          "a dropped playlist of another computer: " + titles(folder).join(QLatin1Char('|')).toStdString());
    const QString notes = folder.notes().join(QLatin1Char('|'));
    check(notes.contains(QStringLiteral("1 track was not found: gone.mp3.")) && notes.contains(QStringLiteral("1 file was left out")),
          "what is not with it is said: " + notes.toStdString());
    check(notes.contains(QStringLiteral("|4 tracks were found by their file names in the playlist's folder.")),
          "found by name only is said: " + notes.toStdString());

    folder.openFolder(asQString(root));
    check(finished(folder) && folder.fileCount() == 5, "the folder is never listed");
    folder.choosePlaylist(asQString(root / "set.m3u8"));
    check(playlistRead(folder), "the playlist is never read");
    check(titles(folder) == expected && twoIsTheDeepOne() && folder.fileCount() == 5,
          "and chosen in its folder: " + titles(folder).join(QLatin1Char('|')).toStdString());

    // One file by two names that differ in capitals: a disk that knows no
    // capitals does it by itself, here a second name of the file does.
    std::error_code ec;
    fs::create_hard_link(root / "one.mp3", root / "ONE.mp3", ec);
    audio::writeFile(root / "capitals.m3u8", "C:\\Set\\one.mp3\nC:\\Set\\ONE.mp3\n");
    folder.openDropped({asQString(root / "capitals.m3u8")});
    check(finished(folder) && titles(folder).size() == 1
              && folder.notes().join(QLatin1Char('|')).contains(QStringLiteral("1 track was found by its file name in the playlist's folder.")),
          "one file is listed twice: " + titles(folder).join(QLatin1Char('|')).toStdString());
}

// The system's dialog reads its folder in the window's own thread.
void startsTheDialogWhereTheDiskAnswers(const fs::path &scratch)
{
    FolderPlayerController folder;
    folder.setProbeForTesting(std::make_shared<MadeUpProbe>());
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 1); });
    folder.openFolder(QStringLiteral("/home/dj/music"));
    check(folder.dialogFolder().isEmpty(), "a folder that has not answered yet");
    check(finished(folder) && folder.dialogFolder() == QStringLiteral("/home/dj/music"), "the folder listed");
    folder.openFolder(QStringLiteral("//server/music"));
    check(finished(folder) && folder.listed() && folder.dialogFolder().isEmpty(), "a folder on a server");
    fs::create_directories(scratch / "dialog");
    folder.openDropped({asQString(scratch / "dialog"), asQString(scratch / "dialog")});
    check(finished(folder) && folder.dialogFolder().isEmpty(), "what was dropped is no folder");
}

// Opening a file that is only online downloads it: it is listed by name.
void leavesOnlineFilesOnline()
{
    FolderPlayerController folder;
    const auto probe = std::make_shared<MadeUpProbe>();
    folder.setProbeForTesting(probe);
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 3); });
    folder.setOnlineOnlyForTesting([](const std::string &path) { return path != "/made/up/000001"; });
    folder.openFolder(QStringLiteral("/made/up"));
    check(finished(folder), "the reading never ended");
    check(probe->reads == 1, "a file that is only online was opened for its tags");
    check(titles(folder)
              == QStringList({QStringLiteral("000000"), QStringLiteral("Title of 000001"), QStringLiteral("000002")}),
          "a file that is only online is listed by its name");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("2 files are only online")),
          "and that is said");
}

// The same through the real walk: what Windows marks as a cloud service's
// own is listed, a folder of it opened, and none of it read.
void listsWhatIsOnlyOnline(const fs::path &scratch)
{
    const fs::path root = scratch / "cloud";
    audio::writeFile(root / "here.mp3", "x");
    audio::writeFile(root / "online.mp3", "x");
    audio::writeFile(root / "online folder" / "too.mp3", "x");
    const auto online = [](const fs::path &path) { return seabass::pathToGenericUtf8(path).find("online") != std::string::npos; };
    seabass::infrastructure::cloudEntriesForTesting() = online;
    FolderPlayerController folder;
    const auto probe = std::make_shared<MadeUpProbe>();
    folder.setProbeForTesting(probe);
    folder.setOnlineOnlyForTesting([online](const std::string &path) { return online(seabass::pathFromUtf8(path)); });
    folder.openFolder(asQString(root));
    check(finished(folder), "the reading never ended");
    seabass::infrastructure::cloudEntriesForTesting() = nullptr;
    check(folder.fileCount() == 3 && probe->reads == 1, "music that is only online is not listed, or was read");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("2 files are only online")),
          "and that is all there is to say");
}

void readsOnPastAFileThatThrows()
{
    FolderPlayerController folder;
    const auto probe = std::make_shared<MadeUpProbe>();
    probe->throwAt = "000001";
    folder.setProbeForTesting(probe);
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 3); });
    folder.openFolder(QStringLiteral("/made/up"));
    check(finished(folder), "the reading never ended");
    check(folder.tagsDone() == 3 && titles(folder).last() == QStringLiteral("Title of 000002"),
          "one file that throws ends the reading of all");
    check(folder.notes().size() == 1 && folder.notes().first().startsWith(QStringLiteral("1 file could not be read")),
          "the file that throws is counted");
}

// Rows that match a search as their tags come in are added between those in
// sight; none of those moves before the reading is over.
void searchesWhileItReads()
{
    FolderPlayerController folder;
    const auto probe = std::make_shared<MadeUpProbe>();
    probe->holdAt = "000300";
    probe->titleOf = [](const std::string &name) {
        return name == "000000" || name == "000200" || name == "000599" ? "a hit" : "nothing";
    };
    folder.setProbeForTesting(probe);
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 600); });
    QAbstractItemModelTester tester(folder.tracks(), QAbstractItemModelTester::FailureReportingMode::Fatal);
    folder.openFolder(QStringLiteral("/made/up"));
    folder.setSearchText(QStringLiteral("hit"));
    check(waitUntil([&] { return probe->holding.load() && folder.tracks()->rowCount() > 0; }),
          "the matches so far are not shown while the rest is read");
    int resets = 0;
    int inserts = 0;
    QObject::connect(folder.tracks(), &QAbstractItemModel::modelReset, &folder, [&] { ++resets; });
    QObject::connect(folder.tracks(), &QAbstractItemModel::rowsInserted, &folder, [&] { ++inserts; });
    probe->letGo = true;
    check(finished(folder), "the reading never ended");
    check(folder.tracks()->rowCount() == 3, "the last match is missing");
    check(resets == 0 && inserts > 0, "the list was taken as new for another row");
}

void sortsWithoutLosingARow()
{
    FolderPlayerController folder;
    folder.setProbeForTesting(std::make_shared<MadeUpProbe>());
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, 30); });
    QAbstractItemModelTester tester(folder.tracks(), QAbstractItemModelTester::FailureReportingMode::Fatal);
    folder.openFolder(QStringLiteral("/made/up"));
    check(finished(folder), "the reading never ended");
    const QPersistentModelIndex kept(folder.tracks()->index(3));
    folder.sortByColumn(QStringLiteral("title"));
    folder.sortByColumn(QStringLiteral("title"));
    check(kept.row() == 26 && folder.rowOf(QStringLiteral("/made/up/000003")) == 26, "a row is lost over a sort");
}

// Twenty thousand files: the limit is far more than any machine needs, and
// only something that grows with the square of them reaches it.
void takesTwentyThousandFiles()
{
    constexpr int Files = 20000;
    FolderPlayerController folder;
    folder.setProbeForTesting(std::make_shared<MadeUpProbe>());
    folder.setScannerForTesting([](const std::string &at, const CancellationToken &) { return madeUpScan(at, Files); });
    QElapsedTimer timer;
    timer.start();
    folder.sortByColumn(QStringLiteral("artist"));
    folder.openFolder(QStringLiteral("/made/up"));
    folder.setSearchText(QStringLiteral("title"));
    check(finished(folder), "the reading never ended");
    check(folder.tracks()->rowCount() == Files && folder.tagsDone() == Files, "files are missing");
    folder.setSearchText(QString());
    QString last;
    bool sorted = true;
    for (int row = 0; row < Files; ++row) {
        const QString artist = value(folder, row, "artist").toString();
        sorted = sorted && last <= artist;
        last = artist;
    }
    check(sorted, "not sorted by artist once every tag is read");
    std::cout << "20,000 files took " << timer.elapsed() << " ms" << std::endl;
    check(timer.elapsed() < 120000, "20,000 files take too long");
}

#ifdef SEABASS_HAVE_TAGLIB
// Longer than Windows takes without its long form (infrastructure/long_paths.hpp).
void readsTagsBehindALongPath(const fs::path &scratch)
{
    using seabass::infrastructure::longPathSafe;
    fs::path deep = scratch / "long";
    fs::create_directories(deep);
    for (int i = 0; i < 6; ++i) {
        deep /= std::string(50, static_cast<char>('a' + i));
        fs::create_directory(longPathSafe(deep));
    }
    const fs::path file = deep / "deep.mp3";
    {
        const std::string bytes =
            audio::id3Tag({music::textFrame("TIT2", "Down here"), music::textFrame("TPE1", "A"), music::textFrame("TALB", "B")})
            + audio::mp3Frames(400);
        std::ofstream out(longPathSafe(file), std::ios::binary);
        out << bytes;
    }
    FolderPlayerController folder;
    folder.setScannerForTesting([path = seabass::pathToGenericUtf8(file)](const std::string &, const CancellationToken &) {
        FolderPlayerController::Scan scan;
        scan.opened = true;
        scan.tracks.push_back(folderTrackFor(path));
        return scan;
    });
    folder.openFolder(asQString(scratch / "long"));
    check(finished(folder), "the reading never ended");
    check(titles(folder) == QStringList(QStringLiteral("Down here")), "the tags behind a long path are not read");
}
#endif

}  // namespace

int main(int argc, char **argv)
{
    const fs::path scratch = seabass::testing::scratchRoot() / "folder_player_controller_test";
    seabass::testing::sandboxSeabassHome(scratch / "home");
    QCoreApplication app(argc, argv);

    listsRealFiles(scratch);
    listsAPlaylist(scratch);
    listsWhatIsDropped(scratch);
    endsWithEitherStickOfADrop(scratch);
    startsTheDialogWhereTheDiskAnswers(scratch);
    findsWhatLiesWithAPlaylist(scratch);
#if defined(__linux__)
    listsEitherOfTwo(scratch);
#endif
    takesTheLastPlaylistChosen();
    findsAccents(scratch);
    saysWhatItCannotRead(scratch);
    survivesALinkLoop(scratch);
    stopsAndStartsAgain();
    endsWithItsStick();
    leavesOnlineFilesOnline();
    listsWhatIsOnlyOnline(scratch);
    readsOnPastAFileThatThrows();
    searchesWhileItReads();
    sortsWithoutLosingARow();
    takesTwentyThousandFiles();
#ifdef SEABASS_HAVE_TAGLIB
    readsTagsBehindALongPath(scratch);
#endif

    if (failures == 0) {
        std::cout << "folder_player_controller_test OK" << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
