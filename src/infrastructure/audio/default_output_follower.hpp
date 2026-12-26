// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QTimer>

class QAudioOutput;
class QMediaPlayer;

namespace seabass::infrastructure::audio
{

// #374: a QAudioOutput stays on the device that was the default when it
// was made. A Bluetooth speaker connected later becomes the system's
// default output and the player goes on playing on the old one; with Qt's
// PipeWire backend the stream cannot even be moved by hand (it is marked
// node.dont-reconnect). This moves the output to the default device each
// time that changes. The player keeps its position and goes on playing.
//
// The only output can also go and come back as the same device (a speaker
// switched off and on). What Qt played on is gone then, and setDevice()
// does nothing for a device it already has, so the player is given its
// output anew.
//
// Gone and back within a moment, it may never be seen missing: the first
// look comes when it is there again (#483). The player then says it plays,
// at a position that stands still, and nothing is heard. So after every
// change of the outputs it is watched until it does go on.
class DefaultOutputFollower : public QObject
{
public:
    // The player with the output it plays on already set.
    explicit DefaultOutputFollower(QMediaPlayer *player, QObject *parent = nullptr);

private:
    void follow();
    void giveOutputAnew();
    void watch();
    void checkItGoesOn();

    QMediaPlayer *m_player;
    QAudioOutput *m_output;
    bool m_outputWasLost = false;
    QTimer m_check;
    qint64 m_positionAtCheck = 0;
    bool m_watching = false;
    int m_moves = 0;
    int m_triesLeft = 0;
};

}  // namespace seabass::infrastructure::audio
