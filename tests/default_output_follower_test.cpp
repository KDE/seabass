// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #374: playback moves to the system's default output when that changes.
// Run through tests/default_output_follower_test.sh, which gives it a
// PipeWire of its own with two silent outputs, "one" (the default) and
// "two": it changes the default output, so never run it on a desktop's.

#include <QAudioDevice>
#include <QAudioOutput>
#include <QCoreApplication>
#include <QDataStream>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QMediaDevices>
#include <QMediaPlayer>
#include <QProcess>
#include <QTemporaryDir>
#include <QUrl>

#include <cmath>
#include <functional>
#include <iostream>

#include "infrastructure/audio/default_output_follower.hpp"
#include "hang_limit.hpp"

namespace
{

int failures = 0;

void check(bool ok, const char *what)
{
    std::cout << (ok ? "ok: " : "FAIL: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

bool waitFor(const std::function<bool()> &condition, int timeoutMs = seabass::tests::HangLimitMs)
{
    QElapsedTimer timer;
    timer.start();
    // The answer that ends the wait is the one that counts: asked again, it
    // may be another one, while the player gets its output anew.
    while (!condition()) {
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    return true;
}

// The rest of the test stands on what a wait waited for, and each of them
// would wait as long again: the first that fails ends it.
struct Stopped
{
};

// Qt never learned of the new default (setDefaultUntilQtKnows()): nothing
// is said about the follower. A Qt that missed one change may miss all that
// follow, so another process has to try: the script runs it again, on a new
// PipeWire.
struct QtNeverKnew
{
};
constexpr int QtNeverKnewExitCode = 75;

void await(const std::function<bool()> &condition, const char *what)
{
    const bool came = waitFor(condition);
    check(came, what);
    if (!came) {
        throw Stopped{};
    }
}

QByteArray pactl(const QStringList &arguments, bool *ok = nullptr)
{
    QProcess process;
    process.start("pactl", arguments);
    const bool ended = process.waitForFinished(seabass::tests::HangLimitMs);
    if (ok != nullptr) {
        *ok = ended && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    }
    if (!ended) {
        check(false, "pactl answers");
        throw Stopped{};
    }
    return process.readAllStandardOutput();
}

void command(const QStringList &arguments, const char *what)
{
    bool ok = false;
    pactl(arguments, &ok);
    check(ok, what);
    if (!ok) {
        throw Stopped{};
    }
}

void setDefault(const char *sink, const char *what)
{
    command({"set-default-sink", sink}, what);
}

// Makes `sink` the default in place of `old`, until Qt knows. Its PulseAudio
// backend can miss a change (1 of 400 runs on a busy machine): the server
// has the new default, no signal comes, and QMediaDevices names the old one
// for good. Its PipeWire backend (6.10.2) has done the same, for reasons not
// known yet; the script shows what it heard. Playback then stays on the old output, and the follower cannot
// know. That case alone is let through, by making the change again, and
// when Qt misses that as well, by ending here.
void setDefaultUntilQtKnows(const char *sink, const char *old, const char *what)
{
    for (int i = 0; i < 3; ++i) {
        setDefault(sink, what);
        if (waitFor([&] { return QMediaDevices::defaultAudioOutput().id() == sink; }, 30000)) {
            return;
        }
        if (pactl({"get-default-sink"}).trimmed() != sink || QMediaDevices::defaultAudioOutput().id() != old) {
            return;  // something else: what comes next fails, and says how things stood
        }
        std::cout << "known Qt fault: the server's default is " << sink << ", Qt still names " << old << std::endl;
        setDefault(old, "the default goes back, to be changed again");
    }
    throw QtNeverKnew{};
}

// The sink PipeWire itself has the playing stream on, not what Qt says. A
// stream on no sink does not count: Qt leaves the one of an output that
// went away behind.
bool streamIsOn(const QByteArray &sink)
{
    QByteArray index;
    for (const QByteArray &line : pactl({"list", "short", "sinks"}).split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() > 1 && fields[1] == sink) {
            index = fields[0];
        }
    }
    int streams = 0;
    bool there = false;
    for (const QByteArray &line : pactl({"list", "short", "sink-inputs"}).split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() > 1 && fields[1] != "4294967295") {
            ++streams;
            there = fields[1] == index;
        }
    }
    return !index.isEmpty() && streams == 1 && there;
}

// 20 minutes of silence, 16-bit mono at 8 kHz: longer than the test may take,
// so that it never ends by itself.
bool writeSilence(const QString &path)
{
    constexpr quint32 rate = 8000;
    constexpr quint32 bytes = rate * 2 * 60 * 20;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32(36 + bytes);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << rate << quint32(rate * 2) << quint16(2) << quint16(16);
    out.writeRawData("data", 4);
    out << bytes;
    return file.write(QByteArray(bytes, '\0')) == bytes;
}

// Where things stood when the test ended early.
struct ToldOnFailure
{
    const QMediaPlayer &player;
    const QAudioOutput &output;

    ~ToldOnFailure()
    {
        if (failures == 0) {
            return;
        }
        const auto shown = [](const QStringList &arguments) {
            QProcess process;
            process.start("pactl", arguments);
            process.waitForFinished(10000);
            return process.readAllStandardOutput().toStdString();
        };
        std::cout << "state " << player.playbackState() << ", position " << player.position() << ", output "
                  << output.device().id().toStdString() << ", default for Qt "
                  << QMediaDevices::defaultAudioOutput().id().toStdString() << ", default for the server "
                  << shown({"get-default-sink"}) << shown({"list", "short", "sinks"})
                  << shown({"list", "short", "sink-inputs"}) << std::flush;
    }
};

void run()
{
    const QTemporaryDir dir;
    const QString track = dir.filePath("silence.wav");
    check(writeSilence(track), "the track is written");
    QMediaPlayer player;
    QAudioOutput output;
    output.setVolume(0.3F);
    player.setAudioOutput(&output);
    const seabass::infrastructure::audio::DefaultOutputFollower follower(&player);

    const ToldOnFailure told{player, output};

    await([] { return QMediaDevices::defaultAudioOutput().id() == "one"; }, "the default output is one");
    player.setSource(QUrl::fromLocalFile(track));
    player.play();
    await([&] { return player.position() > 500; }, "the track plays");
    await([] { return streamIsOn("one"); }, "it plays on one");

    const qint64 before = player.position();
    setDefaultUntilQtKnows("two", "one", "the default is set to two");
    await([] { return streamIsOn("two"); }, "playback moved to two");
    // PulseAudio's streams are moved by the sound server too, and it can be
    // there first.
    await([&] { return output.device().id() == "two"; }, "the output was moved, not only the stream by the sound server");
    check(player.isPlaying(), "it still plays");
    check(player.position() >= before, "it did not start over");
    check(std::abs(output.volume() - 0.3F) < 0.001F, "the volume is kept");
    const qint64 moved = player.position();
    await([&] { return player.position() > moved + 500; }, "it goes on from there");

    // Paused, the next play() has to be on the new default.
    player.pause();
    setDefaultUntilQtKnows("one", "two", "the default is set back to one while paused");
    await([&] { return output.device().id() == "one"; }, "the output moved while paused");
    check(!player.isPlaying(), "moving did not start it");
    player.play();
    await([] { return streamIsOn("one"); }, "it plays on one again");

    // The only output goes and comes back under the same name.
    command({"unload-module", "module-null-sink"}, "both outputs go");
    // WirePlumber puts up a stand-in, auto_null, which Qt's PulseAudio
    // backend (the one before 6.10) lists and its PipeWire one does not.
    await([] {
        const QAudioDevice device = QMediaDevices::defaultAudioOutput();
        return device.isNull() || device.id() == "auto_null";
    }, "there is no output");
    command({"load-module", "module-null-sink", "sink_name=one"}, "one comes back");
    const auto playsOnOneFrom = [&](qint64 position) {
        await([] { return streamIsOn("one"); }, "it plays on one once it is back");
        check(player.isPlaying(), "and still plays");
        check(player.position() >= position, "it did not start over");
        const qint64 back = player.position();
        await([&] { return player.position() > back + 500; }, "and goes on from there");
        await([] { return streamIsOn("one"); }, "still on one");
    };
    playsOnOneFrom(moved);

    // Gone and back before anybody here looks: pactl is waited for without
    // an event being handled, so the player never sees it missing (#483).
    const auto dropsOut = [] {
        command({"unload-module", "module-null-sink"}, "one drops out");
        command({"load-module", "module-null-sink", "sink_name=one"}, "and is back at once");
    };
    qint64 dropped = player.position();
    dropsOut();
    playsOnOneFrom(dropped);

    player.pause();
    dropped = player.position();
    dropsOut();
    // What play() then plays on has to be the one that is there now.
    waitFor([] { return false; }, 300);
    check(!player.isPlaying(), "dropping out did not start it");
    player.play();
    playsOnOneFrom(dropped);
}

}  // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (qgetenv("SEABASS_PRIVATE_PIPEWIRE") != "1") {
        std::cerr << "run tests/default_output_follower_test.sh\n";
        return 2;
    }
    try {
        run();
    } catch (const Stopped &) {
        std::cout << "stopped there" << std::endl;
    } catch (const QtNeverKnew &) {
        std::cout << "stopped there: Qt never named the new default, so nothing can be said about following it" << std::endl;
        if (failures == 0) {
            return QtNeverKnewExitCode;
        }
    }
    std::cout << failures << " failures" << std::endl;
    return failures == 0 ? 0 : 1;
}
