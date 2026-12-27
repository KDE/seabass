// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A track of a folder of this computer (#458) is looked at in the
// background: a server that sleeps does not hold the window, not on a
// click, not on "next". A file that has gone is stepped over. Tracks of a
// library are looked at as they always were. On the real player.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <QCoreApplication>
#include <QStandardItemModel>
#include <QStringList>
#include <QUrl>
#include <QVariantList>

#include "folder_music_fixture.hpp"
#include "gui/playback_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "player_heard.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

namespace fs = std::filesystem;
using seabass::gui::PlaybackController;
using seabass::testing::mediaOf;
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

const QString Folder = QStringLiteral("folder");
const QString Rekordbox = QStringLiteral("rekordbox");

// The drive: answers only while it is awake, and counts who asks.
struct Drive
{
    std::atomic<bool> awake{true};
    std::atomic<int> asked{0};
    std::atomic<int> askedOnTheWindowsThread{0};
};

std::function<bool(const std::string &)> lookingAt(const std::shared_ptr<Drive> &drive)
{
    return [drive, window = std::this_thread::get_id()](const std::string &path) {
        ++drive->asked;
        if (std::this_thread::get_id() == window) {
            ++drive->askedOnTheWindowsThread;
            return false;  // and not held: the test would hang
        }
        while (!drive->awake) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return fs::is_regular_file(seabass::pathFromUtf8(path));
    };
}

void fill(QStandardItemModel &queue, const QStringList &files)
{
    queue.clear();
    queue.setItemRoleNames({{Qt::UserRole, "sourceId"}, {Qt::UserRole + 1, "filePath"}, {Qt::UserRole + 2, "title"}});
    for (const QString &file : files) {
        auto *row = new QStandardItem;
        row->setData(file, Qt::UserRole);
        row->setData(file, Qt::UserRole + 1);
        row->setData(file.section(QLatin1Char('/'), -1), Qt::UserRole + 2);
        queue.appendRow(row);
    }
}

void load(PlaybackController &player, const QString &format, const QString &file)
{
    player.load(format, QString(), file, file, file.section(QLatin1Char('/'), -1), QString(), QString(), QVariantList());
}

bool playsOn(PlaybackController &player, const QString &file)
{
    return waitUntil([&] { return player.currentSourceId() == file && player.playing() && player.position() > 0; });
}

}  // namespace

int main(int argc, char **argv)
{
    const fs::path scratch = seabass::testing::scratchRoot() / "playback_folder_check_test";
    seabass::testing::sandboxSeabassHome(scratch / "home");
    QCoreApplication app(argc, argv);

    const auto at = [&](const char *name) { return QString::fromStdString(seabass::pathToGenericUtf8(scratch / name)); };
    const QString one = at("one.wav");
    const QString two = at("two.wav");
    const QString three = at("three.wav");
    const QString gone = at("gone.wav");
    const QString goneToo = at("gone too.wav");
    for (const char *name : {"one.wav", "two.wav", "three.wav"}) {
        seabass::test_fixture::folder_music::writePlayableWav(scratch / name);
    }

    const auto drive = std::make_shared<Drive>();
    QStandardItemModel queue;
    PlaybackController player;
    player.setFolderFileCheckForTesting(lookingAt(drive));

    // A click while the drive sleeps.
    fill(queue, {one, gone, goneToo, two, three});
    player.setQueue(&queue, Folder, QString());
    drive->awake = false;
    load(player, Folder, one);
    check(player.hasTrack() && player.title() == QStringLiteral("one.wav"), "the track shows before the drive answers");
    check(!player.playing() && player.playWhenExtracted(), "it is about to play, and the play key says so");
    check(!player.extractingAudio(), "nothing is taken out of a backup");
    check(player.hasNext(), "there is a next track, without the drive having been asked");
    player.togglePlay();
    check(!player.playWhenExtracted(), "a press meanwhile counts");
    player.togglePlay();
    drive->awake = true;
    check(playsOn(player, one), "it plays once the drive answers");
    check(player.errorMessage().isEmpty(), "with no error");

    // Next, over the two files that have gone, while the drive sleeps.
    drive->awake = false;
    QStringList left;
    QObject::connect(&player, &PlaybackController::advanced, &player, [&](const QString &id) { left << id; });
    player.next();
    check(player.currentSourceId() == gone, "next moves on at once");
    drive->awake = true;
    check(playsOn(player, two), "files that have gone are stepped over");
    check(player.errorMessage().isEmpty(), "and leave no error behind");
    check(left == QStringList({one, gone}), "the page is told of each step");
    player.previous();
    check(playsOn(player, one), "and back over them");

    // Paused meanwhile: it lands paused, also behind a file that has gone.
    drive->awake = false;
    player.next();
    player.pause();
    drive->awake = true;
    check(waitUntil([&] { return player.currentSourceId() == two && player.duration() > 0; }), "the next track loads");
    check(!player.playing() && !player.playWhenExtracted(), "a pause is lost on the way");

    // Stopped meanwhile: nothing starts later.
    drive->awake = false;
    load(player, Folder, three);
    player.stop();
    drive->awake = true;
    waitUntil([] { return false; }, 300);
    check(!player.hasTrack() && !player.playing(), "a track stopped before its file was found plays all the same");

    // Picked by hand, a file that has gone is said, not stepped over.
    player.setQueue(&queue, Folder, QString());
    load(player, Folder, gone);
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "a file that has gone is never said");
    check(player.currentSourceId() == gone && player.errorMessage().contains(QStringLiteral("gone.wav"))
              && player.errorMessage().contains(QStringLiteral("Open the folder again")),
          "which file, and what to do");
    check(!player.playing() && !player.playWhenExtracted() && player.duration() == 0, "the old track is left in the player");

    // No file left to step to.
    fill(queue, {one, gone, goneToo});
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays after one that could not");
    player.next();
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "nothing left to play is never said");
    check(player.currentSourceId() == gone && !player.playing(), "it stays on the first that has gone");
    check(drive->askedOnTheWindowsThread == 0, "a folder's file was looked at on the window's own thread");

    // A library's tracks: at once, on this thread, by nothing of the above.
    const int askedBefore = drive->asked;
    fill(queue, {one, gone, two});
    player.setQueue(&queue, Rekordbox, QString());
    load(player, Rekordbox, one);
    check(mediaOf(player)->source() == QUrl::fromLocalFile(one), "a library's track is with the player at once");
    check(playsOn(player, one), "and plays");
    player.next();
    check(player.currentSourceId() == two && mediaOf(player)->source() == QUrl::fromLocalFile(two),
          "next passes over a file that is not there before it moves");
    load(player, Rekordbox, gone);
    check(player.errorMessage().startsWith(QStringLiteral("audio file not found")), "one that is not there is said at once");
    check(drive->asked == askedBefore, "the folder's way was taken for a library");
    player.stop();

    if (failures == 0) {
        std::cout << "playback_folder_check_test OK" << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
