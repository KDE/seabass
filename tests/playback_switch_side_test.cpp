// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The other library's side of a track shown while it plays (#397): both
// libraries name one file, so the QMediaPlayer itself is listened to here.
// It must hear nothing of the switch, not only end up where it was.

#include <cassert>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#include <QCoreApplication>
#include <QList>
#include <QMediaPlayer>
#include <QStandardItemModel>
#include <QStringList>
#include <QVariantMap>

#include "gui/playback_controller.hpp"
#ifdef Q_OS_LINUX
#include "gui/mpris_service.hpp"
#endif
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

namespace fs = std::filesystem;
using seabass::gui::PlaybackController;
using seabass::tests::waitUntil;

namespace
{

// A minute of 8 kHz mono: long enough that no stall of the machine reaches
// its end within a case.
void writeWav(const fs::path &path)
{
    constexpr std::uint32_t rate = 8000;
    constexpr std::uint32_t dataBytes = rate * 2 * 60;
    std::ofstream out(path, std::ios::binary);
    const auto number = [&out](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            out.put(static_cast<char>((value >> (8 * i)) & 0xff));
        }
    };
    out << "RIFF";
    number(36 + dataBytes, 4);
    out << "WAVEfmt ";
    number(16, 4);
    number(1, 2);
    number(1, 2);
    number(rate, 4);
    number(rate * 2, 4);
    number(2, 2);
    number(16, 2);
    out << "data";
    number(dataBytes, 4);
    for (std::uint32_t i = 0; i < dataBytes / 2; ++i) {
        number((i * 7) & 0xfff, 2);
    }
    assert(out.good());
}

QString asQString(const fs::path &path)
{
    return QString::fromStdString(seabass::pathToUtf8(path));
}

const QVariantList Cues{QVariantMap{{QStringLiteral("kind"), QStringLiteral("hot")},
                                    {QStringLiteral("hotCueNumber"), 1},
                                    {QStringLiteral("positionMs"), 4000.0}}};

// The two libraries' sides of one track, with no library to read.
void load(PlaybackController &player, const QString &format, const QString &file, bool plays)
{
    player.load(format, QString(), format + QStringLiteral("-7"), file, format + QStringLiteral(" title"),
                QStringLiteral("artist"), QString(), Cues, QString(), plays);
}
bool switchTo(PlaybackController &player, const QString &format, const QString &file)
{
    return player.switchSide(format, QString(), format + QStringLiteral("-7"), file, format + QStringLiteral(" title"),
                             QStringLiteral("artist"), QString(), Cues);
}
const QString Rekordbox = QStringLiteral("rekordbox");
const QString Engine = QStringLiteral("engine");

double firstCueMs(const PlaybackController &player)
{
    return player.cues().first().toMap().value(QStringLiteral("positionMs")).toDouble();
}
double gridShiftMs(const PlaybackController &player)
{
    return player.detailWaveform().value(QStringLiteral("startMs")).toDouble();
}

QMediaPlayer *mediaOf(PlaybackController &player)
{
    auto *media = player.findChild<QMediaPlayer *>();
    assert(media != nullptr);
    return media;
}

// What the QMediaPlayer says from here on.
struct Heard
{
    explicit Heard(PlaybackController &player) : media(mediaOf(player)), lastMs(media->position())
    {
        QObject::connect(media, &QMediaPlayer::playbackStateChanged, &context,
                         [this](QMediaPlayer::PlaybackState state) {
                             states << QString::number(static_cast<int>(state));
                         });
        QObject::connect(media, &QMediaPlayer::mediaStatusChanged, &context,
                         [this](QMediaPlayer::MediaStatus status) {
                             statuses << QString::number(static_cast<int>(status));
                         });
        QObject::connect(media, &QMediaPlayer::sourceChanged, &context, [this] { ++sources; });
        QObject::connect(media, &QMediaPlayer::positionChanged, &context, [this](qint64 ms) {
            if (ms < lastMs) {
                wentBack << QStringLiteral("%1 to %2").arg(lastMs).arg(ms);
            }
            lastMs = ms;
        });
        QObject::connect(&player, &PlaybackController::seeked, &context, [this](qint64 ms) { seeks << ms; });
    }
    bool nothing() const
    {
        if (states.isEmpty() && statuses.isEmpty() && sources == 0 && wentBack.isEmpty() && seeks.isEmpty()) {
            return true;
        }
        std::cerr << "heard: states [" << states.join(QLatin1Char(' ')).toStdString() << "], statuses ["
                  << statuses.join(QLatin1Char(' ')).toStdString() << "], sources " << sources << ", back ["
                  << wentBack.join(QStringLiteral("; ")).toStdString() << "], seeks " << seeks.size() << std::endl;
        return false;
    }

    QMediaPlayer *media;
    qint64 lastMs;
    QStringList states;
    QStringList statuses;
    int sources = 0;
    QStringList wentBack;
    QList<qint64> seeks;
    QObject context;
};

// Loaded, at `ms`, playing or paused. Buffered, also while paused, is the
// last the player says of a load, and a seek it answers within the call, so
// what it says after this is news.
void settleAt(PlaybackController &player, qint64 ms, bool plays)
{
    auto *media = mediaOf(player);
    assert(waitUntil([&] {
        return player.durationSerial() == player.trackSerial() && media->mediaStatus() == QMediaPlayer::BufferedMedia
            && player.playing() == plays;
    }));
    player.seek(ms);
    assert(waitUntil([&] { return plays ? player.position() > ms + 100 : player.position() == ms; }));
}

template <typename Case>
void runCase(const char *name, Case run)
{
    std::cout << name << std::endl;
    run();
    std::cout << name << " OK" << std::endl;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: playback_switch_side_test <beat-click fixture dir>\n";
        return 2;
    }
    QCoreApplication app(argc, argv);
    const fs::path scratch = seabass::testing::scratchRoot() / "playback-switch-side-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch / "folder");
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const fs::path wavPath = scratch / "track.wav";
    writeWav(wavPath);
    fs::copy_file(wavPath, scratch / "copy.wav");
    fs::copy_file(fs::path(argv[1]) / "beats-D-lame-44100.mp3", scratch / "track.mp3");
    const QString wav = asQString(wavPath);
    const QString copy = asQString(scratch / "copy.wav");
    const QString mp3 = asQString(scratch / "track.mp3");

    for (const QString &file : {wav, mp3}) {
        runCase(file == wav ? "case 1 (playing: there and back, the player hears nothing)"
                            : "case 1b (the same with an MP3)", [&] {
            PlaybackController player;
            load(player, Rekordbox, file, true);
            settleAt(player, 2000, true);
            Heard heard(player);
            const qint64 length = player.duration();
            for (const QString &side : {Engine, Rekordbox}) {
                const int serial = player.trackSerial();
                const qint64 before = player.position();
                // What a listener is told while it is told: this side, its
                // length known, still playing.
                int told = 0;
                QObject context;
                QObject::connect(&player, &PlaybackController::trackChanged, &context, [&] {
                    ++told;
                    assert(player.currentFormat() == side && player.switchingSide());
                    assert(player.durationSerial() == player.trackSerial());
                    assert(player.playing() && player.duration() == length);
                });
                assert(switchTo(player, side, file));
                assert(told == 1 && !player.switchingSide());
                assert(player.trackSerial() != serial && player.durationSerial() == player.trackSerial());
                assert(player.currentFormat() == side && player.currentSourceId() == side + QStringLiteral("-7"));
                assert(player.title() == side + QStringLiteral(" title"));
                assert(player.playing() && player.position() >= before);
                // Played on for a while: what the player would say late is in.
                assert(waitUntil([&] { return player.position() >= before + 300; }));
            }
            assert(heard.nothing());
            assert(player.duration() == length);
        });
    }

    runCase("case 2 (playing: two quick switches in one go)", [&] {
        PlaybackController player;
        load(player, Rekordbox, wav, true);
        settleAt(player, 2000, true);
        Heard heard(player);
        const qint64 before = player.position();
        assert(switchTo(player, Engine, wav) && switchTo(player, Rekordbox, wav));
        assert(waitUntil([&] { return player.position() >= before + 300; }));
        assert(player.playing() && player.currentFormat() == Rekordbox);
        assert(heard.nothing());
    });

    runCase("case 3 (paused: stays paused where it was)", [&] {
        PlaybackController player;
        load(player, Rekordbox, wav, false);
        settleAt(player, 2000, false);
        Heard heard(player);
        const qint64 before = player.position();
        for (const QString &side : {Engine, Rekordbox}) {
            assert(switchTo(player, side, wav));
            // For something that does not come: a short wait, all of it.
            waitUntil([] { return false; }, 200);
            assert(!player.playing() && player.position() == before);
            assert(player.durationSerial() == player.trackSerial());
        }
        assert(heard.nothing());
        // Play goes on from there.
        player.play();
        assert(waitUntil([&] { return player.playing() && player.position() > before; }));
        assert(heard.wentBack.isEmpty());
    });

    // Both a play and a seek asked for before the file has loaded.
    runCase("case 4 (a file still loading, with a seek kept for it: both survive)", [&] {
        PlaybackController player;
        load(player, Rekordbox, wav, true);
        auto *media = mediaOf(player);
        Heard heard(player);
        player.seek(20000);
        // Qt's FFmpeg player says it has loaded from the event loop, not
        // turned here. What is checked holds for one that had it at once too.
        const auto status = media->mediaStatus();
        const bool known = player.durationSerial() == player.trackSerial();
        std::cout << "  switched in media status " << static_cast<int>(status) << std::endl;
        assert(switchTo(player, Engine, wav));
        assert(media->mediaStatus() == status && (player.durationSerial() == player.trackSerial()) == known);
        assert(waitUntil([&] { return player.playing() && player.position() > 20000; }));
        // The length came for the side shown now, and the seek landed once.
        assert(player.durationSerial() == player.trackSerial() && player.duration() > 0);
        assert(player.currentFormat() == Engine);
        assert(heard.seeks.size() == 1 && heard.seeks.first() == 20000);
        assert(heard.sources == 0);
        assert(!heard.states.contains(QString::number(static_cast<int>(QMediaPlayer::StoppedState))));
        assert(player.position() < 40000);
    });

    // The cues are held on rekordbox's timeline, a grid on its library's:
    // after the switch they are where a load of that side puts them.
    runCase("case 5 (an MP3's cues and grid are where a load of that side puts them)", [&] {
        PlaybackController loaded;
        load(loaded, Rekordbox, mp3, false);
        const double rekordboxCue = firstCueMs(loaded);
        const double rekordboxGrid = gridShiftMs(loaded);
        load(loaded, Engine, mp3, false);
        const double engineCue = firstCueMs(loaded);
        const double engineGrid = gridShiftMs(loaded);
        assert(engineCue != 4000.0 && rekordboxGrid != engineGrid);

        PlaybackController player;
        load(player, Rekordbox, mp3, false);
        settleAt(player, 2000, false);
        assert(switchTo(player, Engine, mp3));
        assert(firstCueMs(player) == engineCue && gridShiftMs(player) == engineGrid);
        assert(switchTo(player, Rekordbox, mp3));
        assert(firstCueMs(player) == rekordboxCue && gridShiftMs(player) == rekordboxGrid);
        // The playhead goes to the cue as it is drawn.
        assert(player.jumpToHotCue(1));
        assert(waitUntil([&] { return std::abs(static_cast<double>(player.position()) - rekordboxCue) <= 1.0; }));
    });

    runCase("case 6 (other audio, or none: refused with nothing changed, then load() as ever)", [&] {
        PlaybackController player;
        assert(!switchTo(player, Engine, wav));   // nothing loaded
        load(player, Rekordbox, wav, true);
        settleAt(player, 2000, true);
        Heard heard(player);
        const int serial = player.trackSerial();
        int changes = 0;
        QObject context;
        QObject::connect(&player, &PlaybackController::trackChanged, &context, [&] { ++changes; });
        QObject::connect(&player, &PlaybackController::trackAboutToChange, &context, [&] { ++changes; });
        assert(!switchTo(player, Engine, copy));
        assert(!switchTo(player, Engine, asQString(scratch / "missing.wav")));
        assert(!switchTo(player, Engine, QString()));
        assert(changes == 0 && player.trackSerial() == serial && player.currentFormat() == Rekordbox);
        assert(player.playing() && heard.nothing());
        load(player, Engine, copy, false);
        assert(heard.sources == 1 && !player.playing() && player.position() < 100);
        assert(waitUntil([&] { return player.durationSerial() == player.trackSerial(); }));
    });

    runCase("case 7 (the same track loaded again still starts from its beginning)", [&] {
        PlaybackController player;
        load(player, Rekordbox, wav, true);
        settleAt(player, 20000, true);
        assert(switchTo(player, Engine, wav));
        load(player, Engine, wav, true);
        assert(player.position() < 100);
        assert(waitUntil([&] { return player.playing() && player.position() > 0; }));
        assert(player.position() < 20000);
    });

    runCase("case 8 (the same file spelled another way is the same file)", [&] {
        PlaybackController player;
        load(player, Rekordbox, wav, true);
        settleAt(player, 2000, true);
        Heard heard(player);
        const qint64 before = player.position();
        assert(switchTo(player, Engine, asQString(scratch / "folder") + QStringLiteral("/../track.wav")));
        assert(waitUntil([&] { return player.position() >= before + 200; }));
        assert(heard.nothing());
    });

    // The queue is rekordbox's: nothing comes next on Engine's side, and
    // back on rekordbox's the list goes on.
    runCase("case 9 (the queue goes on after the switch back)", [&] {
        QStandardItemModel queue;
        queue.setItemRoleNames({{Qt::UserRole, "sourceId"}, {Qt::UserRole + 1, "filePath"}});
        for (const auto &[id, file] : QList<std::pair<QString, QString>>{{Rekordbox + QStringLiteral("-7"), wav},
                                                                         {QStringLiteral("next"), copy}}) {
            auto *row = new QStandardItem;
            row->setData(id, Qt::UserRole);
            row->setData(file, Qt::UserRole + 1);
            queue.appendRow(row);
        }
        PlaybackController player;
        player.setQueue(&queue, Rekordbox, QString());
        load(player, Rekordbox, wav, false);
        assert(player.hasNext());
        settleAt(player, 2000, false);
        assert(switchTo(player, Engine, wav));
        assert(!player.hasNext());
        assert(switchTo(player, Rekordbox, wav));
        assert(player.hasNext());
    });

#ifdef Q_OS_LINUX
    // A desktop applet starts a new track id at 0: the id stays while the
    // audio does. No session bus is needed for what the service holds.
    runCase("case 10 (MPRIS: the same track id, the new side's title)", [&] {
        PlaybackController player;
        seabass::gui::MprisService service(&player);
        const auto *mpris = service.findChild<seabass::gui::MprisPlayerAdaptor *>();
        assert(mpris != nullptr);
        load(player, Rekordbox, wav, false);
        settleAt(player, 2000, false);
        const QString id = mpris->trackPath();
        assert(switchTo(player, Engine, wav));
        assert(mpris->trackPath() == id);
        assert(mpris->metadata().value(QStringLiteral("xesam:title")).toString() == QStringLiteral("engine title"));
        load(player, Engine, wav, false);
        assert(mpris->trackPath() != id);
    });
#endif

    std::cout << "playback_switch_side_test OK" << std::endl;
    return 0;
}
