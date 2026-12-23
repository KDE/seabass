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
    while (!condition() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    return condition();
}

bool setDefault(const char *sink)
{
    return QProcess::execute("pactl", {"set-default-sink", sink}) == 0;
}

// The sink PipeWire itself has the playing stream on, not what Qt says. A
// stream on no sink does not count: Qt leaves the one of an output that
// went away behind.
bool streamIsOn(const QByteArray &sink)
{
    const auto run = [](const QStringList &arguments) {
        QProcess process;
        process.start("pactl", arguments);
        process.waitForFinished();
        return process.readAllStandardOutput();
    };
    QByteArray index;
    for (const QByteArray &line : run({"list", "short", "sinks"}).split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() > 1 && fields[1] == sink) {
            index = fields[0];
        }
    }
    int streams = 0;
    bool there = false;
    for (const QByteArray &line : run({"list", "short", "sink-inputs"}).split('\n')) {
        const auto fields = line.split('\t');
        if (fields.size() > 1 && fields[1] != "4294967295") {
            ++streams;
            there = fields[1] == index;
        }
    }
    return !index.isEmpty() && streams == 1 && there;
}

// 30 s of silence, 16-bit mono at 44.1 kHz.
bool writeSilence(const QString &path)
{
    constexpr quint32 rate = 44100;
    constexpr quint32 bytes = rate * 2 * 30;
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

}  // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (qgetenv("SEABASS_PRIVATE_PIPEWIRE") != "1") {
        std::cerr << "run tests/default_output_follower_test.sh\n";
        return 2;
    }

    const QTemporaryDir dir;
    const QString track = dir.filePath("silence.wav");
    check(writeSilence(track), "the track is written");
    QMediaPlayer player;
    QAudioOutput output;
    output.setVolume(0.3F);
    player.setAudioOutput(&output);
    const seabass::infrastructure::audio::DefaultOutputFollower follower(&player);

    check(waitFor([] { return QMediaDevices::defaultAudioOutput().id() == "one"; }), "the default output is one");
    player.setSource(QUrl::fromLocalFile(track));
    player.play();
    check(waitFor([&] { return player.position() > 500; }), "the track plays");
    check(waitFor([] { return streamIsOn("one"); }), "it plays on one");

    const qint64 before = player.position();
    check(setDefault("two"), "the default is set to two");
    check(waitFor([] { return streamIsOn("two"); }), "playback moved to two");
    check(output.device().id() == "two", "because the output was moved, not by the sound server");
    check(player.isPlaying(), "it still plays");
    check(player.position() >= before, "it did not start over");
    check(std::abs(output.volume() - 0.3F) < 0.001F, "the volume is kept");
    const qint64 moved = player.position();
    check(waitFor([&] { return player.position() > moved + 500; }), "it goes on from there");

    // Paused, the next play() has to be on the new default.
    player.pause();
    check(setDefault("one"), "the default is set back to one while paused");
    check(waitFor([&] { return output.device().id() == "one"; }), "the output moved while paused");
    check(!player.isPlaying(), "moving did not start it");
    player.play();
    check(waitFor([] { return streamIsOn("one"); }), "it plays on one again");

    // The only output goes and comes back under the same name.
    check(QProcess::execute("pactl", {"unload-module", "module-null-sink"}) == 0, "both outputs go");
    // WirePlumber puts up a stand-in, auto_null, which Qt's PulseAudio
    // backend (the one before 6.10) lists and its PipeWire one does not.
    check(waitFor([] {
              const QAudioDevice device = QMediaDevices::defaultAudioOutput();
              return device.isNull() || device.id() == "auto_null";
          }),
          "there is no output");
    check(QProcess::execute("pactl", {"load-module", "module-null-sink", "sink_name=one"}) == 0, "one comes back");
    check(waitFor([] { return streamIsOn("one"); }), "it plays on one once it is back");
    check(player.isPlaying(), "and still plays");
    const qint64 back = player.position();
    check(waitFor([&] { return player.position() > back + 500; }), "and goes on from there");

    std::cout << failures << " failures" << std::endl;
    return failures == 0 ? 0 : 1;
}
