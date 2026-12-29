// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A track of a folder of this computer (#458) is looked at in the
// background: a server that sleeps does not hold the window, not on a
// click, not on "next". A file that has gone, or that will not play, is
// stepped over. Tracks of a
// library are looked at as they always were. On the real player.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QStandardItemModel>
#include <QStringList>
#include <QUrl>
#include <QVariantList>

#include "folder_music_fixture.hpp"
#include "gui/playback_controller.hpp"
#include "gui/player_cover_file.hpp"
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

// A small PNG, another for each number.
QByteArray pictureNumber(int number)
{
    QImage image(QSize(4, 4), QImage::Format_RGB32);
    image.fill(QColor(number, 40, 80));
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    check(image.save(&buffer, "PNG"), "the test's picture cannot be made");
    return bytes;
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

    // A file that is there and will not play: stepped over at the end of a
    // track and by next and previous, said when it was picked by hand.
    const QString broken = at("broken.wav");
    const QString brokenToo = at("broken too.wav");
    for (const char *name : {"broken.wav", "broken too.wav"}) {
        seabass::test_fixture::audio::writeFile(scratch / name, "this is no music at all");
    }
    QStringList errors;
    QObject::connect(&player, &PlaybackController::errorMessageChanged, &player, [&] {
        if (!player.errorMessage().isEmpty()) {
            errors << player.errorMessage();
        }
    });
    fill(queue, {one, broken, gone, brokenToo, two});
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays");
    errors.clear();
    player.next();
    check(playsOn(player, two), "files that will not play are stepped over");
    check(errors.isEmpty(), "and nothing is said of them");
    player.previous();
    check(playsOn(player, one), "and back over them");
    player.seek(player.duration() - 200);
    check(playsOn(player, two), "a file that will not play ends the music when the track before it is over");

    load(player, Folder, broken);
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "a file that will not play is never said");
    waitUntil([] { return false; }, 300);
    check(player.currentSourceId() == broken && player.errorMessage().contains(QStringLiteral("broken.wav"))
              && player.errorMessage().contains(QStringLiteral("cannot be played")),
          "picked by hand it stays, with its name: " + player.errorMessage().toStdString());
    check(!player.playing() && !player.playWhenExtracted(), "a file that will not play looks as if it did");

    // Paused before the player has given its answer: it lands paused.
    fill(queue, {one, broken, two});
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays");
    player.next();
    player.pause();
    check(waitUntil([&] { return player.currentSourceId() == two && player.duration() > 0; }), "the next track loads");
    waitUntil([] { return false; }, 200);
    check(!player.playing() && !player.playWhenExtracted(), "a pause is lost over a file that will not play");

    // None that plays: one round, and it is said.
    fill(queue, {one, broken, brokenToo});
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays");
    left.clear();
    player.next();
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "nothing left that plays is never said");
    waitUntil([] { return false; }, 300);
    check(player.errorMessage().startsWith(QStringLiteral("The last 2 files")),
          "how many were tried: " + player.errorMessage().toStdString());
    check(left == QStringList({one, broken}) && !player.playing(), "it goes round again");

    // Many that will not play: it gives up after twenty, not at the end.
    QStringList many{one};
    for (int i = 0; i < 30; ++i) {
        const std::string name = "broken " + std::to_string(i) + ".wav";
        seabass::test_fixture::audio::writeFile(scratch / name, "this is no music at all");
        many << at(name.c_str());
    }
    fill(queue, many);
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays");
    player.next();
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "a long list that will not play is never said");
    check(player.currentSourceId() == many.at(20) && player.errorMessage().startsWith(QStringLiteral("The last 20 files")),
          "it stops after twenty: " + player.errorMessage().toStdString());

    // Paused and on again while the player opens the file.
    fill(queue, {one, broken, two});
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays");
    int pressed = 0;
    const auto pressing = QObject::connect(mediaOf(player), &QMediaPlayer::sourceChanged, &player, [&](const QUrl &source) {
        if (source == QUrl::fromLocalFile(broken)) {
            ++pressed;
            player.togglePlay();
            player.togglePlay();
        }
    });
    player.next();
    check(playsOn(player, two) && pressed == 1, "the second press is lost over a file that will not play");
    QObject::disconnect(pressing);

    // The list turned round at every step: no file is tried twice.
    const auto turning = QObject::connect(&player, &PlaybackController::advanced, &player, [&] {
        fill(queue, player.currentSourceId() == broken ? QStringList{broken, brokenToo} : QStringList{brokenToo, broken});
    });
    fill(queue, {one, broken, brokenToo});
    load(player, Folder, one);
    check(playsOn(player, one), "a track plays");
    left.clear();
    player.next();
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "a list that changes is walked for ever");
    check(left.size() == 2, "a file that will not play is tried again");
    QObject::disconnect(turning);
    check(drive->askedOnTheWindowsThread == 0, "a folder's file was looked at on the window's own thread");

#ifdef SEABASS_HAVE_TAGLIB
    // What the list has not read of a file, the player reads when it plays
    // it, and says so once, as of the same track.
    const QString tagged = at("tagged.mp3");
    seabass::test_fixture::folder_music::writeTaggedMp3(scratch / "tagged.mp3", "The Title", "The Artist", "",
                                                       pictureNumber(200).toStdString());
    int told = 0;
    int toldOfTheSame = 0;
    const auto telling = QObject::connect(&player, &PlaybackController::trackChanged, &player, [&] {
        ++told;
        toldOfTheSame += player.switchingSide() ? 1 : 0;
    });
    load(player, Folder, tagged);
    check(player.title() == QStringLiteral("tagged.mp3") && player.artworkPath().isEmpty(), "the list's words come first");
    check(waitUntil([&] { return !player.artworkPath().isEmpty(); }), "the cover inside the file is not found");
    check(player.title() == QStringLiteral("The Title") && player.artist() == QStringLiteral("The Artist"),
          "the title in the file is not shown");
    check(player.artworkPath() == QUrl::fromLocalFile(tagged).toString(), "the cover is the file's own");
    check(told == 2 && toldOfTheSame == 1, "the same track is told as another");
    check(!player.artworkIsFile() && player.artworkFile().isEmpty(), "an audio file is no image for the desktop");
    // With the desktop's controls on, the picture is a file of the cache.
    player.wantArtworkFileForTesting();
    int pictures = 0;
    const auto picturesTold = QObject::connect(&player, &PlaybackController::artworkFileChanged, &player, [&] { ++pictures; });
    load(player, Folder, tagged);
    check(player.artworkFile().isEmpty(), "the last track's picture stays");
    check(waitUntil([&] { return !player.artworkFile().isEmpty(); }), "the desktop gets no picture");
    check(pictures == 1, "the desktop is not told of the picture");
    const fs::path picture = seabass::pathFromUtf8(QUrl(player.artworkFile()).toLocalFile().toStdString());
    check(fs::file_size(picture) == static_cast<std::uintmax_t>(pictureNumber(200).size()), "the picture is not the file's");
    check(picture.parent_path().filename() == "player-covers", "the picture is not in the cache folder");
    load(player, Folder, one);
    check(player.artworkFile().isEmpty(), "the next track starts with the last one's picture");
    check(playsOn(player, one) && player.artworkFile().isEmpty() && player.artworkPath().isEmpty(),
          "a track without a cover shows the last one's");
    // A recording is no track of a folder, and has no cover.
    load(player, Folder, tagged);
    check(waitUntil([&] { return !player.artworkFile().isEmpty(); }), "the desktop gets no picture");
    player.loadFile(QString(), QString(), one, QStringLiteral("A recording"), QString());
    check(player.artworkFile().isEmpty(), "a recording shows the last track's picture");
    load(player, Folder, tagged);
    check(waitUntil([&] { return !player.artworkFile().isEmpty(); }), "the desktop gets no picture");
    player.stop();
    check(player.artworkFile().isEmpty(), "a picture stays with nothing loaded");
    QObject::disconnect(picturesTold);
    QObject::disconnect(telling);

    // Its words change as a track does: the player bar is told before.
    {
        QStringList seen;
        QObject context;
        QObject::connect(&player, &PlaybackController::trackAboutToChange, &context,
                         [&] { seen << QStringLiteral("before ") + player.title(); });
        QObject::connect(&player, &PlaybackController::trackChanged, &context,
                         [&] { seen << QStringLiteral("after ") + player.title(); });
        load(player, Folder, tagged);
        seen.clear();
        check(waitUntil([&] { return player.title() == QStringLiteral("The Title"); }), "the title is never read");
        check(seen == QStringList({QStringLiteral("before tagged.mp3"), QStringLiteral("after The Title")}),
              "the bar is not told before the words change");
    }

    // The next track is loaded while this one's words are being read: they
    // are not laid on it. Asked for as the file goes to the player, so it
    // runs before any answer, and the drive then keeps the next track waiting.
    {
        QObject context;
        QObject::connect(mediaOf(player), &QMediaPlayer::sourceChanged, &context, [&](const QUrl &source) {
            if (source == QUrl::fromLocalFile(tagged)) {
                QMetaObject::invokeMethod(&context, [&] {
                    drive->awake = false;
                    load(player, Folder, one);
                }, Qt::QueuedConnection);
            }
        });
        player.stop();
        load(player, Folder, tagged);
        check(waitUntil([&] { return player.currentSourceId() == one; }), "the next track is never loaded");
        waitUntil([] { return false; }, 500);
        check(player.title() == QStringLiteral("one.wav") && player.artworkPath().isEmpty() && player.artworkFile().isEmpty(),
              "a track has the title or cover of the one before it");
        drive->awake = true;
        check(playsOn(player, one), "the next track never plays");
    }

    // The desktop's controls switched on while a track plays.
    {
        PlaybackController late;
        load(late, Folder, tagged);
        check(waitUntil([&] { return !late.artworkPath().isEmpty(); }), "the cover inside the file is not found");
        late.wantArtworkFileForTesting();
        check(waitUntil([&] { return !late.artworkFile().isEmpty(); }), "the desktop has no picture until the next track");
        late.stop();
    }
    // One cut short, by a full disk say, is written again; and the folder
    // does not grow with every track ever played.
    fs::resize_file(picture, 3);
    const fs::path again = seabass::pathFromUtf8(seabass::gui::writePlayerCover(pictureNumber(200)).toStdString());
    check(again == picture && fs::file_size(picture) == static_cast<std::uintmax_t>(pictureNumber(200).size()),
          "a damaged picture stays");
    // Used again, it is among the newest: another window's clean-up leaves it.
    const QString pictureName = QString::fromStdString(seabass::pathToUtf8(picture));
    {
        QFile file(pictureName);
        check(file.open(QIODevice::ReadWrite)
                  && file.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime),
              "the picture's time cannot be set");
    }
    seabass::gui::writePlayerCover(pictureNumber(200));
    check(QFileInfo(pictureName).lastModified() > QDateTime::currentDateTime().addSecs(-3600),
          "a picture used again counts as an old one");
    check(seabass::gui::writePlayerCover("no image at all").isEmpty(), "the desktop is given what is no image");
    check(seabass::gui::writePlayerCover(pictureNumber(1) + QByteArray(seabass::gui::LargestPlayerCover, 'x')).isEmpty(),
          "the desktop is given a huge picture");
    fs::path last;
    for (int i = 0; i < seabass::gui::KeptPlayerCovers + 5; ++i) {
        last = seabass::pathFromUtf8(seabass::gui::writePlayerCover(pictureNumber(i)).toStdString());
    }
    const auto kept = std::distance(fs::directory_iterator(picture.parent_path()), fs::directory_iterator());
    check(kept == seabass::gui::KeptPlayerCovers && fs::exists(last), "the pictures kept: " + std::to_string(kept));
#endif

    // A row its library has not read, in a list that waits while a folder's
    // plays on: refused as in any other.
    {
        auto *kept = new QStandardItemModel;
        fill(*kept, {one, three});
        load(player, Folder, one);
        player.keepQueue(kept, Folder, QString());
        QStandardItemModel library;
        fill(library, {two});
        library.setItemRoleNames({{Qt::UserRole, "sourceId"}, {Qt::UserRole + 1, "filePath"}, {Qt::UserRole + 3, "unreadable"}});
        library.item(0)->setData(true, Qt::UserRole + 3);
        player.setQueue(&library, Rekordbox, QString());
        load(player, Rekordbox, two);
        check(player.currentSourceId() == one, "a row its library has not read is played");
        player.stop();
    }

    // The loudness of the track playing, made from its audio in the
    // background and kept for the session.
    {
        std::atomic<bool> hold{true};
        std::atomic<bool> holdTwo{false};
        std::atomic<int> reads{0};  // decodes past the wait for the player
        std::atomic<int> began{0};
        std::atomic<int> waited{0};  // decodes that found the player not seen yet
        std::atomic<int> ended{0};
        const auto level = [&](double low) { return std::vector<seabass::domain::WaveformColumn>(5, {low, 0.0, 0.0}); };
        player.setFolderWaveformDecoderForTesting([&](const std::string &file, const std::function<bool()> &cancelled,
                                                      const std::function<bool()> &waits) {
            ++began;
            // Nothing is read before the player has been seen to play.
            waited += waits() ? 1 : 0;
            while (waits() && !cancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            ++reads;
            while (((file == one.toStdString() && hold) || (file == two.toStdString() && holdTwo)) && !cancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            ++ended;
            return file == three.toStdString() ? std::vector<seabass::domain::WaveformColumn>{}
                                               : level(file == one.toStdString() ? 0.25 : 0.75);
        });
        const auto low = [&] { return player.waveform().isEmpty() ? -1.0 : player.waveform().first().toMap().value(QStringLiteral("low")).toDouble(); };
        const int before = player.folderWaveformDecodes();
        load(player, Folder, one);
        check(playsOn(player, one) && waitUntil([&] { return began == 1; }), "the music waits for its waveform");
        check(player.waveform().isEmpty(), "a waveform before there is one");

        // Held up while the player has nothing to play, by what it says or by
        // a position that stands still; not while it is paused.
        using P = QMediaPlayer;
        check(PlaybackController::waitsForData(P::StalledMedia, true, true) && PlaybackController::waitsForData(P::BufferingMedia, true, true)
                  && PlaybackController::waitsForData(P::LoadingMedia, false, false)
                  && PlaybackController::waitsForData(P::BufferedMedia, true, false),
              "a player short of data is not seen");
        check(!PlaybackController::waitsForData(P::BufferedMedia, true, true) && !PlaybackController::waitsForData(P::LoadedMedia, false, false),
              "a player that has its data holds the waveform up");
        // Another track meanwhile: the first one's decode ends, and is not shown.
        holdTwo = true;
        load(player, Folder, two);
        check(playsOn(player, two) && player.waveform().isEmpty(), "the second track waits for its waveform");
        // The player hears nothing of it as it lands.
        {
            int heard = 0;
            const QObject listener;
            QObject::connect(&player, &PlaybackController::trackChanged, &listener, [&] { ++heard; });
            QObject::connect(mediaOf(player), &QMediaPlayer::sourceChanged, &listener, [&] { ++heard; });
            QObject::connect(mediaOf(player), &QMediaPlayer::playbackStateChanged, &listener, [&] { ++heard; });
            QObject::connect(mediaOf(player), &QMediaPlayer::mediaStatusChanged, &listener, [&] { ++heard; });
            check(waitUntil([&] { return reads == 2; }), "the player plays, and is said to wait");
            check(waited == 2, "a file is read before the player has been looked at");
            const qint64 at = player.position();
            holdTwo = false;
            check(waitUntil([&] { return low() == 0.75; }), "the second track's waveform never comes");
            check(waitUntil([&] { return player.position() > at + 200; }) && player.playing(), "the music stops for its waveform");
            check(heard == 0, "the player is told of a waveform");
        }
        check(waitUntil([&] { return ended == 2; }), "a decode nobody waits for goes on");
        waitUntil([] { return false; }, 100);
        check(low() == 0.75 && player.waveformLook() == QStringLiteral("engine"), "the first track's waveform lands on the second");

        // Cut off, it is not kept; made to the end, it is, until the file changes.
        hold = false;
        load(player, Folder, one);
        check(player.waveform().isEmpty(), "the last track's waveform stays");
        check(waitUntil([&] { return low() == 0.25; }), "cut off once, it never comes");
        load(player, Folder, two);
        check(waitUntil([&] { return low() == 0.75; }) && began == 3, "made before, it is made again");
        QFile changed(two);
        check(changed.open(QIODevice::ReadWrite) && changed.setFileTime(QDateTime::currentDateTime().addDays(-3), QFileDevice::FileModificationTime),
              "the test cannot set a file's time");
        changed.close();
        load(player, Folder, two);
        check(waitUntil([&] { return began == 4 && low() == 0.75; }), "a changed file keeps the old waveform");

        // One that cannot be decoded plays on without. It may have been the
        // drive: the next time it is tried again.
        load(player, Folder, three);
        check(playsOn(player, three) && waitUntil([&] { return ended == 5; }), "it is not tried");
        waitUntil([] { return false; }, 100);
        check(player.waveform().isEmpty() && player.errorMessage().isEmpty(), "a waveform that cannot be made is no error");
        load(player, Folder, three);
        check(waitUntil([&] { return player.folderWaveformDecodes() - before == 5; }) && began == 6, "and not tried again");

        // Stopped while one is being made: the drive is left in peace.
        check(changed.open(QIODevice::ReadWrite) && changed.setFileTime(QDateTime::currentDateTime().addDays(-2), QFileDevice::FileModificationTime),
              "the test cannot set a file's time again");
        changed.close();
        holdTwo = true;
        load(player, Folder, two);
        check(waitUntil([&] { return began == 7; }) && ended == 6, "a changed file is not tried again");
        player.stop();
        check(waitUntil([&] { return ended == 7; }), "a decode goes on for a player that was stopped");
        holdTwo = false;
        check(player.waveform().isEmpty(), "a waveform without a track");
    }

    // The next two in the queue are prepared once the track playing has its
    // own (#552): one file at a time, a click first, and other tracks once
    // the queue has others next.
    {
        QStringList files;
        for (int i = 0; i < 6; ++i) {
            const std::string name = "ahead " + std::to_string(i) + ".wav";
            seabass::test_fixture::folder_music::writePlayableWav(scratch / name);
            files << at(name.c_str());
        }
        std::mutex mutex;
        QStringList began;
        QString held;  // its decode goes on until it is another's turn
        int cutOff = 0;
        std::atomic<int> atOnce{0};
        std::atomic<int> most{0};
        player.setFolderWaveformDecoderForTesting([&](const std::string &file, const std::function<bool()> &cancelled,
                                                      const std::function<bool()> &waits) {
            while (waits() && !cancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (cancelled()) {
                return std::vector<seabass::domain::WaveformColumn>{};
            }
            most = std::max(most.load(), ++atOnce);
            const QString path = QString::fromStdString(file);
            const auto isHeld = [&] {
                const std::lock_guard<std::mutex> lock(mutex);
                return held == path;
            };
            {
                const std::lock_guard<std::mutex> lock(mutex);
                began << path;
            }
            while (isHeld() && !cancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (cancelled()) {
                const std::lock_guard<std::mutex> lock(mutex);
                ++cutOff;
            }
            --atOnce;
            return std::vector<seabass::domain::WaveformColumn>(5, {0.5, 0.0, 0.0});
        });
        const auto hold = [&](const QString &file) {
            const std::lock_guard<std::mutex> lock(mutex);
            held = file;
        };
        const auto done = [&] {
            const std::lock_guard<std::mutex> lock(mutex);
            return began;
        };
        const auto cut = [&] {
            const std::lock_guard<std::mutex> lock(mutex);
            return cutOff;
        };
        const auto names = [&] {
            QStringList out;
            for (const QString &file : done()) {
                out << file.section(QLatin1Char('/'), -1).section(QLatin1Char(' '), 1).left(1);
            }
            return out.join(QLatin1Char(' ')).toStdString();
        };

        fill(queue, files);
        player.setQueue(&queue, Folder, QString());
        hold(files[0]);
        load(player, Folder, files[0]);
        check(playsOn(player, files[0]) && waitUntil([&] { return done().size() == 1; }), "the track playing has no turn");
        fill(queue, files);  // a change in the list does not take its turn
        waitUntil([] { return false; }, 500);
        check(done() == files.mid(0, 1), "another is prepared before the track playing: " + names());
        hold({});
        check(waitUntil([&] { return done().size() == 3; }), "the next two are not prepared: " + names());
        waitUntil([] { return false; }, 800);
        check(done() == files.mid(0, 3), "not the next two in their order, or more: " + names());
        // Their turn: there at once, and one more is prepared.
        hold(files[3]);
        player.next();
        check(waitUntil([&] { return player.currentSourceId() == files[1] && !player.waveform().isEmpty(); }),
              "a waveform prepared is not shown");
        check(waitUntil([&] { return done().size() == 4; }) && done() == files.mid(0, 4), "it was made again: " + names());

        // Clicked while it is prepared: it goes on, and is shown.
        load(player, Folder, files[3]);
        check(playsOn(player, files[3]) && player.waveform().isEmpty(), "the track clicked waits for its waveform");
        waitUntil([] { return false; }, 800);
        check(done().size() == 4 && cut() == 0, "a waveform half made is started again: " + names());
        hold(files[4]);
        check(waitUntil([&] { return !player.waveform().isEmpty(); }), "the waveform prepared never comes to the track clicked");
        check(waitUntil([&] { return done().size() == 5; }), "the one after it is not prepared: " + names());

        // The list changes, and what is next stays: it goes on.
        fill(queue, files);
        waitUntil([] { return false; }, 800);
        check(done().size() == 5 && cut() == 0, "a list that changed began the one in hand again: " + names());

        // Another list order: what is next now is prepared, the one in hand
        // is given up.
        seabass::test_fixture::folder_music::writePlayableWav(scratch / "ahead 6.wav");
        const QString other = at("ahead 6.wav");
        fill(queue, {files[3], other});
        check(waitUntil([&] { return done().size() == 6; }) && done().last() == other && cut() == 1,
              "the queue changed, and the old next one is still in hand: " + names());

        // A click elsewhere: it is first at once.
        fill(queue, {files[3], files[4], files[0]});
        check(waitUntil([&] { return done().size() == 7; }) && done().last() == files[4], "the next one: " + names());
        seabass::test_fixture::folder_music::writePlayableWav(scratch / "ahead 7.wav");
        const QString clicked = at("ahead 7.wav");
        fill(queue, {files[3], files[4], clicked});
        load(player, Folder, clicked);
        check(waitUntil([&] { return !player.waveform().isEmpty(); }) && cut() == 2 && done().last() == clicked,
              "a click waits for what is prepared: " + names());

        // A file that is only online is not fetched for it.
        player.setFolderFileOnlineOnlyForTesting([path = files[4].toStdString()](const std::string &file) { return file == path; });
        hold({});
        seabass::test_fixture::folder_music::writePlayableWav(scratch / "ahead 8.wav");
        const QString last = at("ahead 8.wav");
        fill(queue, {clicked, files[4], last});
        check(waitUntil([&] { return done().last() == last; }), "one that is only online holds up the next: " + names());
        check(done().count(files[4]) == 2, "a file is downloaded for a waveform nobody has asked for");
        check(most == 1, "two files are decoded at once");

        // A copy or a restore begins to replace what is on the next one's
        // stick (#623): its file is let go of, the one after it is prepared,
        // and the track playing from elsewhere plays on.
        fs::create_directories(scratch / "copied onto");
        seabass::test_fixture::folder_music::writePlayableWav(scratch / "copied onto" / "ahead a.wav");
        seabass::test_fixture::folder_music::writePlayableWav(scratch / "ahead b.wav");
        const QString replaced = at("copied onto/ahead a.wav");
        const QString beside = at("ahead b.wav");
        const int cutBefore = cut();
        hold(replaced);
        fill(queue, {clicked, replaced, beside});
        check(waitUntil([&] { return done().last() == replaced; }), "the next one is not in hand: " + names());
        player.setReadRefusedPlaces({at("copied onto")});
        check(waitUntil([&] { return cut() == cutBefore + 1; }), "the next one's file stays open while it is replaced");
        hold({});
        check(waitUntil([&] { return done().last() == beside; }), "the one after it is not prepared: " + names());
        waitUntil([] { return false; }, 500);
        check(done().count(replaced) == 1, "a file is read while it is replaced: " + names());
        check(player.hasTrack() && player.currentSourceId() == clicked, "the track playing from elsewhere was stopped");
        player.setReadRefusedPlaces({});
        check(waitUntil([&] { return done().count(replaced) == 2; }), "it is not prepared once its stick is read again");

        // Stopped, nothing is prepared any more.
        const qsizetype before = done().size();
        player.stop();
        seabass::test_fixture::folder_music::writePlayableWav(scratch / "ahead 9.wav");
        const QString never = at("ahead 9.wav");
        fill(queue, {never, clicked});
        waitUntil([] { return false; }, 500);
        check(done().size() == before, "a waveform is prepared for a player that was stopped: " + names());
    }

    // A library's broken file stays, with the player's own words, as ever.
    fill(queue, {one, broken, two});
    player.setQueue(&queue, Rekordbox, QString());
    load(player, Rekordbox, one);
    check(playsOn(player, one), "a library's track plays");
    player.next();
    check(waitUntil([&] { return !player.errorMessage().isEmpty(); }), "a library's broken file is never said");
    waitUntil([] { return false; }, 300);
    check(player.currentSourceId() == broken && !player.errorMessage().contains(QStringLiteral("Choose another track")),
          "a library's broken file was stepped over");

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
