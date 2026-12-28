// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Playing music from a folder leaves the folder as it was (#458): the same
// names, sizes, times and bytes, and nothing new in it or beside it, after
// the files were listed, their tags read, the list searched and sorted,
// and tracks played on the real player.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>

#include <QCoreApplication>
#include <QModelIndex>
#include <QStringList>
#include <QVariantList>

#include "folder_music_fixture.hpp"
#include "gui/folder_player_controller.hpp"
#include "gui/playback_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

namespace fs = std::filesystem;
namespace audio = seabass::test_fixture::audio;
namespace music = seabass::test_fixture::folder_music;
using seabass::gui::FolderPlayerController;
using seabass::gui::PlaybackController;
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

struct Entry
{
    bool folder = false;
    std::uintmax_t size = 0;
    fs::file_time_type changed;
    std::string bytes;
    bool operator==(const Entry &) const = default;
};

std::map<std::string, Entry> everythingIn(const fs::path &root)
{
    std::map<std::string, Entry> all;
    for (const fs::directory_entry &found : fs::recursive_directory_iterator(root)) {
        Entry entry;
        entry.folder = found.is_directory();
        entry.changed = fs::last_write_time(found.path());
        if (!entry.folder) {
            entry.size = fs::file_size(found.path());
            std::ifstream in(found.path(), std::ios::binary);
            entry.bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        all.emplace(seabass::pathToGenericUtf8(fs::relative(found.path(), root)), std::move(entry));
    }
    return all;
}

void compare(const std::map<std::string, Entry> &before, const std::map<std::string, Entry> &after)
{
    for (const auto &[name, entry] : before) {
        const auto now = after.find(name);
        if (now == after.end()) {
            check(false, name + " is gone");
            continue;
        }
        check(now->second.size == entry.size, name + " has another size");
        check(now->second.changed == entry.changed, name + " has another time");
        check(now->second.bytes == entry.bytes, name + " has other bytes");
        check(now->second.folder == entry.folder, name + " is of another kind");
    }
    for (const auto &[name, entry] : after) {
        check(before.contains(name), name + " is new");
    }
}

QString value(FolderPlayerController &folder, int row, const char *role)
{
    auto *tracks = folder.tracks();
    return tracks->data(tracks->index(row), tracks->roleNames().key(role)).toString();
}

void playRow(PlaybackController &player, FolderPlayerController &folder, int row)
{
    player.setQueue(folder.tracks(), QStringLiteral("folder"), QString());
    player.load(QStringLiteral("folder"), QString(), value(folder, row, "sourceId"), value(folder, row, "filePath"),
                value(folder, row, "title"), value(folder, row, "artist"), QString(), QVariantList(), QString(), true);
}

}  // namespace

int main(int argc, char **argv)
{
    const fs::path scratch = seabass::testing::scratchRoot() / "folder_player_unchanged_test";
    seabass::testing::sandboxSeabassHome(scratch / "home");
    QCoreApplication app(argc, argv);

    // The parent too: a file made beside the folder is one too many.
    const fs::path parent = scratch / "computer";
    const fs::path root = parent / "Music";
    music::writePlayableWav(root / "b first.wav");
    music::writePlayableWav(root / "sets" / "a second.wav");
    music::writeTaggedMp3(root / "sets" / "deep" / "c.mp3", "Alpha", "Zed", "One", "a picture");
    audio::writeFile(root / "d.flac", audio::flacFile({}));
    audio::writeFile(root / "e.opus", audio::oggOpusFile({"TITLE=Omega"}));
    audio::writeFile(root / "broken.mp3", "this is no music at all");
    audio::writeFile(root / "notes.txt", "leave me alone");
    audio::writeFile(root / "list.m3u", "b first.wav\n");
    fs::create_directories(root / "empty");
    // An old time, so that a rewrite within the clock's grain shows.
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(48);
    for (const fs::directory_entry &found : fs::recursive_directory_iterator(root)) {
        if (!found.is_directory()) {
            fs::last_write_time(found.path(), old);
        }
    }
    const auto before = everythingIn(parent);

    {
        PlaybackController player;
        player.wantArtworkFileForTesting();
        auto folder = std::make_unique<FolderPlayerController>();
        folder->openFolder(QString::fromStdString(seabass::pathToGenericUtf8(root)));
        check(waitUntil([&] { return !folder->scanning() && !folder->readingTags(); }), "the reading never ended");
        // Else the rest would prove nothing: a folder never read stays as it is.
        check(folder->tracks()->rowCount() >= 5, "the folder's music was not listed");

        for (const QString &column : {QStringLiteral("title"), QStringLiteral("artist"), QStringLiteral("album"),
                                      QStringLiteral("duration")}) {
            folder->sortByColumn(column);
            folder->sortByColumn(column);
        }
        folder->sortByColumn(QStringLiteral("duration"));  // by path again
        folder->setSearchText(QStringLiteral(".wav"));
        check(folder->tracks()->rowCount() == 2, "the search did not find the two WAV files");

        if (folder->tracks()->rowCount() == 2) {
            playRow(player, *folder, 0);
            check(waitUntil([&] { return player.playing() && player.position() > 0; }), "the first track never played");
            const QString first = player.currentSourceId();
            player.next();
            check(waitUntil([&] {
                      return player.currentSourceId() != first && player.playing() && player.position() > 0;
                  }),
                  "the next track never played");
            player.seek(20000);
            player.previous();
            player.stop();
        }
        // A playlist of the folder read, and played from.
        folder->setSearchText(QString());
        check(folder->playlists().size() == 1, "the folder's playlist was not found");
        folder->choosePlaylist(QString::fromStdString(seabass::pathToGenericUtf8(root / "list.m3u")));
        check(waitUntil([&] { return !folder->readingPlaylist() && !folder->readingTags(); }), "the playlist was never read");
        check(folder->tracks()->rowCount() == 1, "the playlist's track was not listed");
        if (folder->tracks()->rowCount() == 1) {
            playRow(player, *folder, 0);
            check(waitUntil([&] { return player.playing() && player.position() > 0; }), "the playlist's track never played");
            player.stop();
        }
        // The page left while it reads: no less gentle.
        folder->openFolder(QString::fromStdString(seabass::pathToGenericUtf8(root)));
        folder.reset();
    }
    compare(before, everythingIn(parent));

    if (failures == 0) {
        std::cout << "folder_player_unchanged_test OK" << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
