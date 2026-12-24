// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// What the player's own QMediaPlayer says, for a test that something shown
// beside the audio leaves the audio alone.

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>

#include <QList>
#include <QMediaPlayer>
#include <QObject>
#include <QString>
#include <QStringList>

#include "../src/gui/playback_controller.hpp"
#include "wait_until.hpp"

namespace seabass::testing
{

inline QMediaPlayer *mediaOf(gui::PlaybackController &player)
{
    auto *media = player.findChild<QMediaPlayer *>();
    assert(media != nullptr);
    return media;
}

// What the QMediaPlayer says from here on.
struct Heard
{
    explicit Heard(gui::PlaybackController &player) : media(mediaOf(player)), lastMs(media->position())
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
        QObject::connect(&player, &gui::PlaybackController::seeked, &context, [this](qint64 ms) { seeks << ms; });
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

// For one answer of the player or one small read or save: far more than a busy
// machine needs, and short enough that ctest still shows what did not come.
inline constexpr std::chrono::seconds AnswerLimit{120};
inline constexpr int AnswerLimitMs = static_cast<int>(std::chrono::milliseconds(AnswerLimit).count());

// Loaded, at `ms`, playing or paused. Buffered, also while paused, is the
// last the player says of a load, and a seek it answers within the call, so
// what it says after this is news. Where the seek went is the player's to
// say: 0 is 2 ms into a LAME or Lavc MP3 (#109, PlayerStartGuard).
inline void settleAt(gui::PlaybackController &player, qint64 ms, bool plays)
{
    auto *media = mediaOf(player);
    const auto waitFor = [&](const std::string &what, const std::function<bool()> &done) {
        if (tests::waitUntil(done, AnswerLimitMs)) {
            return;
        }
        std::cerr << "FAIL: not within " << AnswerLimit.count() << " s: " << what << "; the player is at "
                  << player.position() << " ms, " << (player.playing() ? "playing" : "not playing") << ", status "
                  << static_cast<int>(media->mediaStatus()) << ", length of track " << player.durationSerial() << " of "
                  << player.trackSerial() << std::endl;
        std::exit(1);
    };
    waitFor(plays ? "loaded and playing" : "loaded and paused", [&] {
        return player.durationSerial() == player.trackSerial() && media->mediaStatus() == QMediaPlayer::BufferedMedia
            && player.playing() == plays;
    });
    qint64 at = -1;
    QObject context;
    QObject::connect(&player, &gui::PlaybackController::seeked, &context, [&at](qint64 to) { at = to; });
    player.seek(ms);
    const std::string asked = "the seek to " + std::to_string(ms) + " ms";
    waitFor(asked + " is made", [&] { return at >= 0; });
    // Never before what was asked, and past it only by a cut first frame.
    if (at < ms || at > ms + 100) {
        std::cerr << "FAIL: " << asked << " went to " << at << " ms" << std::endl;
        std::exit(1);
    }
    waitFor(plays ? "playing on from " + std::to_string(at) + " ms" : "paused at " + std::to_string(at) + " ms",
            [&] { return plays ? player.position() > at + 100 : player.position() == at; });
}

}  // namespace seabass::testing
